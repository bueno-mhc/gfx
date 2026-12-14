// The AssetManager on one thread (jobs run in pump() unless a test gives a scheduler): registration, requests through
// publication, placeholders, deduplication and priority raises, deadlines and priority order, cancellation, every
// failure, stale handles and generations, eviction and reclamation, bundles, batches, redirects, coroutines, capacity,
// misuse, threaded jobs, shutdown reports.
#include <gtest/gtest.h>

import std;
import gfx.core.log;
import gfx.assets;
import gfx.tests.assets_support;

namespace
{

using namespace gfx;
using namespace gfx::assets;
using gfx::tests::guid;
using gfx::tests::TestBlob;
using gfx::tests::TestNumber;

/// A manager on a memory source with both test types registered; jobs on the owning thread unless @p jobs is given.
struct Fixture
{
    explicit Fixture(AssetManagerConfiguration configuration = {},
                     JobScheduler* jobs = nullptr)
        : manager{AssetManagerDescription{.configuration = configuration, .source = &source, .jobs = jobs}}
    {
        manager.register_type<TestNumber>();
        manager.register_type<TestBlob>();
    }

    void pump(std::uint32_t frames = 1)
    {
        for (std::uint32_t index = 0; index < frames; ++index)
        {
            manager.pump(++frame);
        }
    }

    MemoryAssetSource source;
    AssetManager manager;
    std::uint64_t frame = 0;
};

/// Captures what the asset libraries log while it lives.
class CapturedLog
{
public:
    CapturedLog()
        : m_previous{&log_sink()}
    {
        set_log_sink(&m_sink);
    }

    CapturedLog(const CapturedLog&) = delete;
    auto operator=(const CapturedLog&) -> CapturedLog& = delete;

    ~CapturedLog()
    {
        set_log_sink(m_previous);
    }

    [[nodiscard]] auto contains(std::string_view text) const -> bool
    {
        return std::ranges::any_of(m_sink.records(), [&](const StoredLogRecord& record) { return record.text.find(text) != std::string::npos; });
    }

    [[nodiscard]] auto written() const noexcept -> std::uint64_t
    {
        return m_sink.written();
    }

private:
    MemoryLogSink m_sink{64};
    LogSink* m_previous = nullptr;
};

TEST(AssetManagerTest, AnAssetIsQueuedThenReadyAfterAPump)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 4);

    // Before the pump: QUEUED, and get() gives the placeholder.
    AssetReference<TestNumber> number = fixture.manager.request<TestNumber>(guid(2));
    ASSERT_TRUE(number);
    EXPECT_EQ(fixture.manager.state(number), AssetState::QUEUED);
    EXPECT_EQ(fixture.manager.get(number).value, 0xDEADU);

    // One pump reads, decodes and publishes it (jobs run on the owning thread here).
    fixture.pump();
    EXPECT_EQ(fixture.manager.state(number), AssetState::READY);
    EXPECT_EQ(fixture.manager.get(number).value, 1002U);
    EXPECT_EQ(fixture.manager.get(number.handle()).value, 1002U);
    EXPECT_EQ(fixture.manager.error(number).code, AssetErrorCode::NONE);
    const AssetManagerStatistics statistics = fixture.manager.statistics();
    EXPECT_EQ(statistics.requests, 1U);
    EXPECT_EQ(statistics.started, 1U);
    EXPECT_EQ(statistics.ready, 1U);
    EXPECT_EQ(statistics.live_assets, 1U);
    EXPECT_EQ(statistics.placeholders_served, 1U);
    EXPECT_EQ(statistics.frame, 1U);
    const std::optional<AssetInformation> information = fixture.manager.information(number.untyped().handle());
    ASSERT_TRUE(information);
    EXPECT_EQ(information->guid, guid(2));
    EXPECT_EQ(information->type, "TestNumber");
    EXPECT_EQ(information->state, AssetState::READY);
    EXPECT_EQ(information->references, 1U);
    EXPECT_EQ(information->bytes, 8U);
    EXPECT_EQ(information->requested_frame, 1U);
    EXPECT_EQ(information->ready_frame, 1U);
}

TEST(AssetManagerTest, DuplicateRequestsShareOneAssetAndRaiseItsPriority)
{
    // Three requests, one asset: one read; LOW raised to CRITICAL by a duplicate.
    Fixture fixture{{.dispatches_per_frame = 1}};
    gfx::tests::add_numbers(fixture.source, 3);
    AssetReference<TestNumber> first = fixture.manager.request<TestNumber>(guid(0), {.priority = RequestPriority::LOW});
    AssetReference<TestNumber> other = fixture.manager.request<TestNumber>(guid(1), {.priority = RequestPriority::HIGH});
    AssetReference<TestNumber> second = fixture.manager.request<TestNumber>(guid(0), {.priority = RequestPriority::CRITICAL});
    AssetReference<TestNumber> third = fixture.manager.request<TestNumber>(guid(0));
    EXPECT_EQ(first.handle(), second.handle());
    EXPECT_EQ(first.handle(), third.handle());
    EXPECT_NE(first.handle(), other.handle());
    EXPECT_EQ(fixture.manager.statistics().deduplicated, 2U);

    // The raised request goes first (one dispatch per frame).
    fixture.pump();
    EXPECT_EQ(fixture.manager.state(first), AssetState::READY);
    EXPECT_EQ(fixture.manager.state(other), AssetState::QUEUED);
    fixture.pump();
    EXPECT_EQ(fixture.manager.state(other), AssetState::READY);
    EXPECT_EQ(fixture.source.reads(), 2U);
    EXPECT_EQ(fixture.manager.information(first.untyped().handle())->references, 3U);

    // Another variant is another asset (this one is not in the source).
    AssetReference<TestNumber> variant = fixture.manager.request<TestNumber>(guid(0), {.variant = 1});
    EXPECT_NE(variant.untyped().handle(), first.untyped().handle());
    fixture.pump();
    EXPECT_EQ(fixture.manager.error(variant).code, AssetErrorCode::NOT_FOUND);
}

TEST(AssetManagerTest, RequestsAreServedByPriorityThenDeadlineThenOrder)
{
    // One dispatch per frame: HIGH, then NORMAL by deadline, then NORMAL without, then LOW by deadline, then LOW without.
    Fixture fixture{{.dispatches_per_frame = 1}};
    gfx::tests::add_numbers(fixture.source, 6);
    std::vector<AssetReference<TestNumber>> requests;
    requests.push_back(fixture.manager.request<TestNumber>(guid(0)));                                                 // 4th
    requests.push_back(fixture.manager.request<TestNumber>(guid(1), {.priority = RequestPriority::LOW}));             // 6th
    requests.push_back(fixture.manager.request<TestNumber>(guid(2), {.priority = RequestPriority::HIGH}));            // 1st
    requests.push_back(fixture.manager.request<TestNumber>(guid(3), {.deadline_frames = 5}));                         // 3rd
    requests.push_back(fixture.manager.request<TestNumber>(guid(4), {.deadline_frames = 2}));                         // 2nd
    requests.push_back(fixture.manager.request<TestNumber>(guid(5), {.priority = RequestPriority::LOW, .deadline_frames = 1})); // 5th
    const std::array<std::size_t, 6> order{2, 4, 3, 0, 5, 1};
    for (std::size_t step = 0; step < order.size(); ++step)
    {
        fixture.pump();
        for (std::size_t position = 0; position < order.size(); ++position)
        {
            EXPECT_EQ(fixture.manager.state(requests[order[position]]) == AssetState::READY, position <= step)
                << "after pump " << step + 1 << ", request " << order[position];
        }
    }

    // Only the LOW request due by frame 1 missed its deadline (READY at frame 5).
    EXPECT_EQ(fixture.manager.statistics().deadlines_missed, 1U);
}

TEST(AssetManagerTest, FramesPastTwoToThe32KeepTheirOrderDeadlinesAndReclamation)
{
    // The manager keeps frames as 32-bit words compared in serial order: across frame 2^32 the queue's order by deadline,
    // missed deadlines, the frames information() reports and reclamation stay as below it.
    constexpr std::uint64_t WRAP = std::uint64_t{1} << 32U;
    {
        Fixture fixture{{.dispatches_per_frame = 1}};
        gfx::tests::add_numbers(fixture.source, 4);
        fixture.frame = WRAP - 3;
        fixture.pump(); // frame 2^32 − 2
        std::vector<AssetReference<TestNumber>> requests;
        requests.push_back(fixture.manager.request<TestNumber>(guid(0)));                         // no deadline: 4th
        requests.push_back(fixture.manager.request<TestNumber>(guid(1), {.deadline_frames = 4})); // due 2^32 + 2: 3rd
        requests.push_back(fixture.manager.request<TestNumber>(guid(2), {.deadline_frames = 1})); // due 2^32 − 1: 1st
        requests.push_back(fixture.manager.request<TestNumber>(guid(3), {.deadline_frames = 1})); // due 2^32 − 1: 2nd, late
        const std::array<std::size_t, 4> order{2, 3, 1, 0};
        for (std::size_t step = 0; step < order.size(); ++step)
        {
            fixture.pump(); // frames 2^32 − 1, 2^32, 2^32 + 1, 2^32 + 2
            for (std::size_t position = 0; position < order.size(); ++position)
            {
                EXPECT_EQ(fixture.manager.state(requests[order[position]]) == AssetState::READY, position <= step)
                    << "after pump " << step + 1 << ", request " << order[position];
            }
        }
        EXPECT_EQ(fixture.manager.statistics().deadlines_missed, 1U); // the second one due 2^32 − 1, ready at 2^32
        for (std::size_t position = 0; position < order.size(); ++position)
        {
            const std::optional<AssetInformation> information = fixture.manager.information(requests[order[position]].untyped().handle());
            ASSERT_TRUE(information);
            EXPECT_EQ(information->requested_frame, WRAP - 1) << position;
            EXPECT_EQ(information->ready_frame, WRAP - 1 + position) << position;
        }
        AssetReference<TestNumber> later = fixture.manager.request<TestNumber>(guid(0), {.variant = 1});
        fixture.pump(); // 2^32 + 3
        const std::optional<AssetInformation> information = fixture.manager.information(later.untyped().handle());
        ASSERT_TRUE(information);
        EXPECT_EQ(information->state, AssetState::LOAD_FAILED);
        EXPECT_EQ(information->requested_frame, WRAP + 3);
        EXPECT_EQ(information->ready_frame, WRAP + 3);
    }
    {
        // Evicted at frame 2^32 − 2, readable through 2^32 − 1, reclaimed at 2^32 (reclamation_frames 2).
        Fixture fixture;
        gfx::tests::add_numbers(fixture.source, 1);
        fixture.frame = WRAP - 4;
        AssetReference<TestNumber> number = fixture.manager.request<TestNumber>(guid(0));
        fixture.pump(); // 2^32 − 3
        const AssetHandle<TestNumber> weak = number.handle();
        ASSERT_EQ(fixture.manager.get(weak).value, 1000U);
        number.reset();
        fixture.pump(); // 2^32 − 2
        EXPECT_EQ(fixture.manager.evict_unreferenced(1), 1U);
        fixture.pump(); // 2^32 − 1
        EXPECT_EQ(fixture.manager.state(weak), AssetState::EVICTING);
        fixture.pump(); // 2^32
        EXPECT_EQ(fixture.manager.state(weak), AssetState::UNLOADED);
        EXPECT_EQ(fixture.manager.statistics().live_assets, 0U);
    }
}

TEST(AssetManagerTest, RequestsDroppedBeforeTheirJobStartsAreCancelled)
{
    // Released before any pump: cancelled at no cost (nothing read); its slot reclaimed frames later.
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 2);
    AssetHandle<TestNumber> weak;
    {
        AssetReference<TestNumber> dropped = fixture.manager.request<TestNumber>(guid(0));
        weak = dropped.handle();
    }
    AssetReference<TestNumber> kept = fixture.manager.request<TestNumber>(guid(1));
    fixture.pump();
    EXPECT_EQ(fixture.manager.statistics().cancelled, 1U);
    EXPECT_EQ(fixture.source.reads(), 1U);
    EXPECT_EQ(fixture.manager.state(weak), AssetState::UNLOADED);
    EXPECT_EQ(fixture.manager.state(kept), AssetState::READY);
    EXPECT_EQ(fixture.manager.statistics().live_assets, 2U);
    fixture.pump(2);
    EXPECT_EQ(fixture.manager.statistics().live_assets, 1U);
    EXPECT_EQ(fixture.manager.get(weak).value, 0xDEADU);

    // Requested again: a new asset, read this time.
    AssetReference<TestNumber> again = fixture.manager.request<TestNumber>(guid(0));
    fixture.pump();
    EXPECT_EQ(fixture.manager.get(again).value, 1000U);
}

TEST(AssetManagerTest, FailuresServeThePlaceholderAndSayWhy)
{
    const CapturedLog log;
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 2);
    const std::array<std::byte, 3> refused{std::byte{0xFF}, std::byte{1}, std::byte{2}};
    const std::array<std::byte, 2> throwing{std::byte{0xFE}, std::byte{1}};
    const std::array<std::byte, 3> short_number{std::byte{1}, std::byte{2}, std::byte{3}};
    fixture.source.add<TestBlob>({.guid = guid(10)}, refused);
    fixture.source.add<TestBlob>({.guid = guid(11)}, throwing);
    fixture.source.add<TestNumber>({.guid = guid(12)}, short_number);
    fixture.source.fail_reads({.guid = guid(1)}, 1);

    struct Case
    {
        UntypedAssetReference reference;
        AssetErrorCode code;
    };
    std::vector<Case> cases;
    cases.push_back({fixture.manager.request<TestNumber>(guid(99)).untyped(), AssetErrorCode::NOT_FOUND});
    cases.push_back({fixture.manager.request<TestNumber>(guid(1)).untyped(), AssetErrorCode::READ_FAILED});
    cases.push_back({fixture.manager.request<TestBlob>(guid(10)).untyped(), AssetErrorCode::DECODE_FAILED});
    cases.push_back({fixture.manager.request<TestBlob>(guid(11)).untyped(), AssetErrorCode::DECODE_FAILED});
    cases.push_back({fixture.manager.request<TestBlob>(guid(0)).untyped(), AssetErrorCode::WRONG_TYPE});
    cases.push_back({fixture.manager.request<TestNumber>(guid(12)).untyped(), AssetErrorCode::CORRUPT});
    fixture.pump();
    for (const Case& failure : cases)
    {
        EXPECT_EQ(fixture.manager.state(failure.reference), AssetState::LOAD_FAILED);
        const AssetError error = fixture.manager.error(failure.reference.handle());
        EXPECT_EQ(error.code, failure.code) << gfx::to_string(error.code) << ": " << error.message;
        EXPECT_FALSE(error.message.empty());
        EXPECT_TRUE(error.guid.is_valid());
    }
    EXPECT_EQ(fixture.manager.statistics().failed, cases.size());
    EXPECT_TRUE(log.contains("failed: DECODE_FAILED: the decoder threw an exception")) << log.written();
    EXPECT_EQ(log.written(), cases.size());

    // The placeholder is served; the failed read was injected once, so a new request after eviction succeeds.
    const AssetHandle<TestNumber> failed{fixture.manager.request<TestNumber>(guid(1)).handle()};
    EXPECT_EQ(fixture.manager.get(failed).value, 0xDEADU);
    cases.clear();
    fixture.pump();
    EXPECT_EQ(fixture.manager.evict_unreferenced(100), 6U);
    fixture.pump(2);
    AssetReference<TestNumber> retried = fixture.manager.request<TestNumber>(guid(1));
    fixture.pump();
    EXPECT_EQ(fixture.manager.get(retried).value, 1001U);
}

TEST(AssetManagerTest, VersionsOutsideTheTypesRangeAreRefused)
{
    MemoryAssetSource source;
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>({.minimum_version = 2, .maximum_version = 3});
    const std::array<std::byte, 8> bytes = gfx::tests::number_bytes(7);
    source.add<TestNumber>({.guid = guid(0)}, bytes, 1);
    source.add<TestNumber>({.guid = guid(1)}, bytes, 3);
    source.add<TestNumber>({.guid = guid(2)}, bytes, 4);
    AssetReference<TestNumber> old = manager.request<TestNumber>(guid(0));
    AssetReference<TestNumber> current = manager.request<TestNumber>(guid(1));
    AssetReference<TestNumber> newer = manager.request<TestNumber>(guid(2));
    manager.pump(1);
    EXPECT_EQ(manager.error(old).code, AssetErrorCode::UNSUPPORTED_VERSION);
    EXPECT_EQ(manager.state(current), AssetState::READY);
    EXPECT_EQ(manager.error(newer).code, AssetErrorCode::UNSUPPORTED_VERSION);
}

TEST(AssetManagerTest, EvictedAssetsStayReadableUntilTheirFrameEndsThenHandlesAreStale)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 1);
    AssetReference<TestNumber> number = fixture.manager.request<TestNumber>(guid(0));
    fixture.pump();
    const AssetHandle<TestNumber> weak = number.handle();
    const TestNumber& taken = fixture.manager.get(weak);
    ASSERT_EQ(taken.value, 1000U);

    // Released and evicted: what was taken this frame is still there; the handle now reads EVICTING and the placeholder.
    number.reset();
    fixture.pump();
    EXPECT_EQ(fixture.manager.statistics().unreferenced, 1U);
    EXPECT_EQ(fixture.manager.evict_unreferenced(1), 1U);
    EXPECT_EQ(taken.value, 1000U);
    EXPECT_EQ(fixture.manager.state(weak), AssetState::EVICTING);
    EXPECT_EQ(fixture.manager.get(weak).value, 0xDEADU);

    // reclamation_frames (2) later: reclaimed, the handle stale.
    fixture.pump();
    EXPECT_EQ(fixture.manager.state(weak), AssetState::EVICTING);
    fixture.pump();
    EXPECT_EQ(fixture.manager.state(weak), AssetState::UNLOADED);
    const std::uint64_t stale = fixture.manager.statistics().stale_handles;
    EXPECT_EQ(fixture.manager.get(weak).value, 0xDEADU);
    EXPECT_EQ(fixture.manager.statistics().stale_handles, stale + 1);
    EXPECT_FALSE(fixture.manager.information(UntypedAssetHandle{}));
    EXPECT_EQ(fixture.manager.statistics().live_assets, 0U);
}

TEST(AssetManagerTest, GenerationsWrapAndRecentHandlesStayStale)
{
    // One slot, reused 300 times: generations run 1 .. 255 then 1 again; each of the 254 handles before the current one
    // is stale.
    Fixture fixture{{.maximum_assets = 1, .reclamation_frames = 1}};
    gfx::tests::add_numbers(fixture.source, 2);
    std::deque<UntypedAssetHandle> recent;
    std::vector<std::string> spellings;
    for (std::uint32_t round = 0; round < 300; ++round)
    {
        AssetReference<TestNumber> number = fixture.manager.request<TestNumber>(guid(round % 2));
        ASSERT_TRUE(number) << "round " << round;
        fixture.pump();
        ASSERT_EQ(fixture.manager.get(number).value, 1000U + round % 2);
        for (const UntypedAssetHandle old : recent)
        {
            ASSERT_EQ(fixture.manager.state(old), AssetState::UNLOADED) << std::format("{} in round {}", old, round);
        }
        spellings.push_back(std::format("{}", number.untyped().handle()));
        recent.push_back(number.untyped().handle());
        if (recent.size() > 254)
        {
            recent.pop_front();
        }
        number.reset();
        fixture.pump();
        ASSERT_EQ(fixture.manager.evict_unreferenced(1), 1U);
        fixture.pump();
    }
    EXPECT_EQ(spellings[0], "Asset(index 0, generation 1)");
    EXPECT_EQ(spellings[254], "Asset(index 0, generation 255)");
    EXPECT_EQ(spellings[255], "Asset(index 0, generation 1)");
}

TEST(AssetManagerTest, UnreferencedAssetsAreEvictedLeastRecentlyReleasedFirst)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 3);
    AssetReference<TestNumber> a = fixture.manager.request<TestNumber>(guid(0));
    AssetReference<TestNumber> b = fixture.manager.request<TestNumber>(guid(1));
    AssetReference<TestNumber> c = fixture.manager.request<TestNumber>(guid(2));
    fixture.pump();
    const AssetHandle<TestNumber> handle_a = a.handle();
    const AssetHandle<TestNumber> handle_b = b.handle();
    const AssetHandle<TestNumber> handle_c = c.handle();

    // Released b, a, c: b goes first.
    b.reset();
    a.reset();
    c.reset();
    fixture.pump();
    EXPECT_EQ(fixture.manager.statistics().unreferenced, 3U);
    EXPECT_EQ(fixture.manager.evict_unreferenced(1), 1U);
    EXPECT_EQ(fixture.manager.state(handle_b), AssetState::EVICTING);

    // a requested again (no read: it is cached), so only c can go.
    AssetReference<TestNumber> again = fixture.manager.request<TestNumber>(guid(0));
    EXPECT_EQ(again.handle(), handle_a);
    EXPECT_EQ(fixture.manager.state(again), AssetState::READY);
    EXPECT_EQ(fixture.manager.evict_unreferenced(10), 1U);
    EXPECT_EQ(fixture.manager.state(handle_c), AssetState::EVICTING);
    EXPECT_EQ(fixture.manager.state(handle_a), AssetState::READY);
    EXPECT_EQ(fixture.source.reads(), 3U);
    EXPECT_EQ(fixture.manager.statistics().evicted, 2U);
}

TEST(AssetManagerTest, FarMoreAssetsThanSlotsLoadInTurnWithoutRefusals)
{
    // 64 slots, 10 000 assets streamed through them (64 at a time, released, evicted, reclaimed): every one loads, none is
    // refused — the deduplication words belong to the source's entries, nothing accumulates per GUID ever requested.
    Fixture fixture{{.maximum_assets = 64, .reclamation_frames = 1}};
    gfx::tests::add_numbers(fixture.source, 10000);
    std::array<AssetReference<TestNumber>, 32> window{};
    std::uint64_t loaded = 0;
    for (std::uint64_t first = 0; first < 10000; first += window.size())
    {
        for (std::size_t index = 0; index < window.size() && first + index < 10000; ++index)
        {
            window[index] = fixture.manager.request<TestNumber>(guid(first + index));
        }
        fixture.pump();
        for (std::size_t index = 0; index < window.size() && first + index < 10000; ++index)
        {
            loaded += fixture.manager.get(window[index]).value == 1000 + first + index ? 1U : 0U;
            window[index].reset();
        }
        fixture.pump();
        static_cast<void>(fixture.manager.evict_unreferenced(64));
        fixture.pump();
    }
    EXPECT_EQ(loaded, 10000U);
    EXPECT_EQ(fixture.manager.statistics().capacity_failures, 0U);
    EXPECT_EQ(fixture.manager.statistics().ready, 10000U);
}

TEST(AssetManagerTest, MetadataPerAssetIsMeasured)
{
    // 65 536 assets requested, then loaded on four threads: the table, entry words, load records, pointer arrays and error
    // messages per asset stay within the prompt's 128 bytes (AM0 measured 191.5, AM2 253.5; AM10 moved what only a load
    // needs into records as many as the loads at once).
    ThreadJobScheduler jobs{4};
    Fixture fixture{{.maximum_assets = 65536}, &jobs};
    gfx::tests::add_numbers(fixture.source, 65536);
    std::vector<AssetGuid> guids;
    for (std::uint64_t number = 0; number < 65536; ++number)
    {
        guids.push_back(guid(number));
    }
    std::vector<AssetReference<TestNumber>> references(guids.size());
    fixture.manager.request_batch<TestNumber>(guids, {}, references);
    const auto per_asset = [&]
    {
        const AssetManagerStatistics statistics = fixture.manager.statistics();
        EXPECT_EQ(statistics.slots_allocated, 65536U);
        return static_cast<double>(statistics.metadata_bytes) / 65536.0;
    };
    const double requested = per_asset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    while (fixture.manager.statistics().ready < 65536U && std::chrono::steady_clock::now() < deadline)
    {
        fixture.pump();
    }
    ASSERT_EQ(fixture.manager.statistics().ready, 65536U);
    const double loaded = per_asset();
    std::cout << std::format("metadata: {:.1f} bytes per asset requested, {:.1f} loaded ({} bytes for 65 536 assets)\n", requested, loaded,
                             fixture.manager.statistics().metadata_bytes);
    EXPECT_LE(requested, 128.0);
    EXPECT_LE(loaded, 128.0);
    for (std::uint64_t number = 0; number < 65536; number += 4099)
    {
        EXPECT_EQ(fixture.manager.get(references[number]).value, 1000 + number) << number;
    }
}

TEST(AssetManagerTest, BundlesLoadObserveAndPinTheirMembers)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 2);
    const std::array<std::byte, 5> blob{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}};
    fixture.source.add<TestBlob>({.guid = guid(5)}, blob);

    // Two numbers, a blob (types found through the source) and a GUID nobody knows (refused).
    const std::array guids{guid(0), guid(1), guid(5), guid(77)};
    Bundle bundle = fixture.manager.request_bundle(guids, RequestPriority::CRITICAL);
    ASSERT_EQ(bundle.size(), 4U);
    EXPECT_FALSE(bundle.references()[3]);
    BundleProgress progress = fixture.manager.progress(bundle);
    EXPECT_EQ(progress.total, 4U);
    EXPECT_EQ(progress.ready, 0U);
    EXPECT_EQ(progress.failed, 1U);
    EXPECT_EQ(progress.bytes_total, 21U);
    EXPECT_FALSE(progress.complete());
    fixture.pump();
    progress = fixture.manager.progress(bundle);
    EXPECT_EQ(progress.ready, 3U);
    EXPECT_EQ(progress.bytes_ready, 21U);
    EXPECT_TRUE(progress.complete());
    EXPECT_EQ(fixture.manager.get(fixture.manager.request<TestBlob>(guid(5))).size, 5U);

    // Pinned while the bundle lives; evictable once it is cleared.
    fixture.pump();
    EXPECT_EQ(fixture.manager.evict_unreferenced(10), 0U);
    bundle.clear();
    fixture.pump();
    EXPECT_EQ(fixture.manager.evict_unreferenced(10), 3U);
}

TEST(AssetManagerTest, BatchesRequestEveryGuidAtOnce)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 150);
    std::vector<AssetGuid> guids;
    for (std::uint64_t number = 0; number < 150; ++number)
    {
        guids.push_back(guid(number));
    }
    std::vector<AssetReference<TestNumber>> references(guids.size());
    fixture.manager.request_batch<TestNumber>(guids, {.priority = RequestPriority::HIGH}, references);
    EXPECT_EQ(fixture.manager.statistics().requests, 150U);
    fixture.pump();
    for (std::size_t index = 0; index < references.size(); ++index)
    {
        ASSERT_EQ(fixture.manager.get(references[index]).value, 1000U + index);
    }
    std::vector<AssetReference<TestNumber>> too_few(3);
    EXPECT_THROW(fixture.manager.request_batch<TestNumber>(guids, {}, too_few), AssetManagerError);
}

TEST(AssetManagerTest, RedirectsLeadRequestsToTheNewGuid)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 3);
    fixture.manager.set_redirects(AssetRedirects{std::array{AssetRedirect{guid(40), guid(2)}}});
    AssetReference<TestNumber> renamed = fixture.manager.request<TestNumber>(guid(40));
    AssetReference<TestNumber> current = fixture.manager.request<TestNumber>(guid(2));
    EXPECT_EQ(renamed.handle(), current.handle());
    fixture.pump();
    EXPECT_EQ(fixture.manager.get(renamed).value, 1002U);
    EXPECT_EQ(fixture.manager.information(renamed.untyped().handle())->guid, guid(2));

    // Replaced: later requests follow the new table (the old one is freed frames later).
    fixture.manager.set_redirects(AssetRedirects{std::array{AssetRedirect{guid(40), guid(1)}}});
    AssetReference<TestNumber> moved = fixture.manager.request<TestNumber>(guid(40));
    fixture.pump(3);
    EXPECT_EQ(fixture.manager.get(moved).value, 1001U);
}

/// Loads two numbers one after the other and adds them.
auto
sum_of_two(AssetManager& manager) -> Task<std::uint64_t>
{
    Task<AssetReference<TestNumber>> first = manager.load_async<TestNumber>(guid(0));
    const AssetReference<TestNumber> a = co_await first;
    Task<AssetReference<TestNumber>> second = manager.load_async<TestNumber>(guid(1));
    const AssetReference<TestNumber> b = co_await second;
    co_return manager.get(a).value + manager.get(b).value;
}

TEST(AssetManagerTest, CoroutinesResumeInThePumpThatPublishesTheirAsset)
{
    Fixture fixture;
    gfx::tests::add_numbers(fixture.source, 2);

    // A load completes in the pump that publishes its asset.
    Task<AssetReference<TestNumber>> loading = fixture.manager.load_async<TestNumber>(guid(1));
    EXPECT_FALSE(loading.done());
    EXPECT_EQ(fixture.manager.statistics().waiting_coroutines, 1U);
    fixture.pump();
    ASSERT_TRUE(loading.done());
    EXPECT_EQ(fixture.manager.get(loading.result()).value, 1001U);
    EXPECT_EQ(fixture.manager.statistics().waiting_coroutines, 0U);

    // Chained loads (the second asset is cached by then, but awaited all the same).
    Task<std::uint64_t> sum = sum_of_two(fixture.manager);
    gfx::tests::pump_until(fixture.manager, fixture.frame, [&] { return sum.done(); });
    ASSERT_TRUE(sum.done());
    EXPECT_EQ(sum.result(), 2001U);

    // A failing load completes too; a task destroyed while it waits leaves nothing behind.
    Task<AssetReference<TestNumber>> missing = fixture.manager.load_async<TestNumber>(guid(50));
    {
        Task<AssetReference<TestNumber>> abandoned = fixture.manager.load_async<TestNumber>(guid(51));
        EXPECT_EQ(fixture.manager.statistics().waiting_coroutines, 2U);
    }
    EXPECT_EQ(fixture.manager.statistics().waiting_coroutines, 1U);
    fixture.pump();
    ASSERT_TRUE(missing.done());
    EXPECT_EQ(fixture.manager.state(missing.result()), AssetState::LOAD_FAILED);
}

TEST(AssetManagerTest, AFullTableRefusesRequestsWithEmptyReferences)
{
    Fixture fixture{{.maximum_assets = 2}};
    gfx::tests::add_numbers(fixture.source, 3);
    AssetReference<TestNumber> a = fixture.manager.request<TestNumber>(guid(0));
    AssetReference<TestNumber> b = fixture.manager.request<TestNumber>(guid(1));
    AssetReference<TestNumber> refused = fixture.manager.request<TestNumber>(guid(2));
    EXPECT_TRUE(a && b);
    EXPECT_FALSE(refused);
    EXPECT_EQ(fixture.manager.state(refused), AssetState::UNLOADED);
    EXPECT_EQ(fixture.manager.error(refused).code, AssetErrorCode::CAPACITY_EXCEEDED);
    EXPECT_EQ(fixture.manager.get(refused).value, 0xDEADU);
    EXPECT_EQ(fixture.manager.statistics().capacity_failures, 1U);

    // Room again once one is evicted and reclaimed.
    fixture.pump();
    a.reset();
    fixture.pump();
    EXPECT_EQ(fixture.manager.evict_unreferenced(1), 1U);
    fixture.pump(2);
    AssetReference<TestNumber> admitted = fixture.manager.request<TestNumber>(guid(2));
    EXPECT_TRUE(admitted);
    fixture.pump();
    EXPECT_EQ(fixture.manager.get(admitted).value, 1002U);
}

TEST(AssetManagerTest, MisuseIsRefusedWithDescriptiveErrors)
{
    // Descriptions that cannot work.
    MemoryAssetSource source;
    EXPECT_THROW(AssetManager{AssetManagerDescription{}}, AssetManagerError);
    EXPECT_THROW((AssetManager{AssetManagerDescription{.configuration = {.maximum_assets = 0}, .source = &source}}), AssetManagerError);
    EXPECT_THROW((AssetManager{AssetManagerDescription{.configuration = {.reclamation_frames = 0}, .source = &source}}), AssetManagerError);

    // A type registered twice, a type never registered, an empty version range.
    AssetManager manager{AssetManagerDescription{.source = &source}};
    manager.register_type<TestNumber>();
    EXPECT_TRUE(manager.is_registered<TestNumber>());
    EXPECT_FALSE(manager.is_registered<TestBlob>());
    EXPECT_THROW(manager.register_type<TestNumber>(), AssetManagerError);
    EXPECT_THROW(static_cast<void>(manager.request<TestBlob>(guid(0))), AssetManagerError);
    EXPECT_THROW(manager.register_type<TestBlob>({.minimum_version = 3, .maximum_version = 2}), AssetManagerError);

    // The owning thread is the first to pump; others are refused.
    manager.pump(1);
    std::exception_ptr thrown;
    std::jthread{[&]
                 {
                     try
                     {
                         manager.pump(2);
                     }
                     catch (...)
                     {
                         thrown = std::current_exception();
                     }
                 }}
        .join();
    ASSERT_TRUE(thrown);
    EXPECT_THROW(std::rethrow_exception(thrown), InvalidUsageError);
}

TEST(AssetManagerTest, ThreadedJobsLoadEveryAssetWithinTheirBudget)
{
    // Four threads, reads that take 200 µs: never more jobs at once than configured.
    ThreadJobScheduler scheduler{4};
    Fixture fixture{{.jobs_in_flight = 6}, &scheduler};
    gfx::tests::add_numbers(fixture.source, 200);
    fixture.source.set_read_delay(std::chrono::microseconds{200});
    std::vector<AssetReference<TestNumber>> references;
    for (std::uint64_t number = 0; number < 200; ++number)
    {
        references.push_back(fixture.manager.request<TestNumber>(guid(number)));
    }
    std::uint32_t most_in_flight = 0;
    gfx::tests::pump_until(fixture.manager, fixture.frame,
                           [&]
                           {
                               most_in_flight = std::max(most_in_flight, fixture.manager.statistics().in_flight);
                               return fixture.manager.statistics().ready == 200;
                           },
                           100000);
    for (std::size_t index = 0; index < references.size(); ++index)
    {
        ASSERT_EQ(fixture.manager.get(references[index]).value, 1000U + index);
    }
    EXPECT_EQ(fixture.manager.statistics().started, 200U);
    EXPECT_LE(most_in_flight, 6U);
    EXPECT_GT(most_in_flight, 1U);
    EXPECT_EQ(fixture.manager.configuration().jobs_in_flight, 6U);
}

TEST(AssetManagerTest, ShutdownReportsAssetsStillReferenced)
{
    const CapturedLog log;
    MemoryAssetSource source;
    gfx::tests::add_numbers(source, 1);
    std::optional<AssetManager> manager{std::in_place, AssetManagerDescription{.source = &source}};
    manager->register_type<TestNumber>();
    // Leaked on purpose: a reference outliving its manager must never be released (its destructor would call the
    // destroyed manager). The test only checks the report.
    auto* leaked = new AssetReference<TestNumber>(manager->request<TestNumber>(guid(0)));
    manager->pump(1);
    ASSERT_EQ(manager->state(*leaked), AssetState::READY);
    manager.reset();
    EXPECT_TRUE(log.contains("still has 1 references at shutdown"));
    EXPECT_TRUE(log.contains("1 assets still referenced"));
}

} // namespace
