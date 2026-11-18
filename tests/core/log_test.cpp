// gfx.core.log: records reach the sink set (or the default one) when their severity is kept, texts are cut at
// LOG_MESSAGE_CAPACITY without splitting a UTF-8 character, MemoryLogSink keeps the latest records in a ring, and several
// threads may log at once.
#include <gtest/gtest.h>

import std;
import gfx.core.enums;
import gfx.core.log;

namespace
{

using namespace gfx;

/// Sets a sink and a severity for one test, then puts the defaults back.
class LogTest : public testing::Test
{
protected:
    void SetUp() override
    {
        set_log_sink(&m_sink);
        set_log_severity(LogSeverity::VERBOSE);
    }

    void TearDown() override
    {
        set_log_sink(nullptr);
        set_log_severity(DEFAULT_LOG_SEVERITY);
    }

    MemoryLogSink m_sink{4};
};

TEST_F(LogTest, RecordsReachTheSinkWithTheirSeverityOriginAndFormattedText)
{
    log_message(LogSeverity::WARNING, "gfx::animation::GPU_RESOLVER", "{} characters skinned on the {}", 12, "CPU");
    const std::vector<StoredLogRecord> records = m_sink.records();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].severity, LogSeverity::WARNING);
    EXPECT_EQ(records[0].origin, "gfx::animation::GPU_RESOLVER");
    EXPECT_EQ(records[0].text, "12 characters skinned on the CPU");
    EXPECT_LE(records[0].time, std::chrono::steady_clock::now());
}

TEST_F(LogTest, RecordsBelowTheMinimumSeverityAreDropped)
{
    set_log_severity(LogSeverity::WARNING);
    EXPECT_FALSE(log_enabled(LogSeverity::INFORMATION));
    EXPECT_TRUE(log_enabled(LogSeverity::CRITICAL));
    log_message(LogSeverity::VERBOSE, "test", "dropped");
    log_message(LogSeverity::INFORMATION, "test", "dropped");
    log_message(LogSeverity::WARNING, "test", "kept");
    log_message(LogSeverity::CRITICAL, "test", "kept too");
    const std::vector<StoredLogRecord> records = m_sink.records();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].text, "kept");
    EXPECT_EQ(records[1].text, "kept too");
}

TEST_F(LogTest, TheRingKeepsTheLatestRecordsOldestFirst)
{
    for (int index = 0; index < 10; ++index)
    {
        log_message(LogSeverity::INFORMATION, "test", "record {}", index);
    }
    EXPECT_EQ(m_sink.written(), 10U);
    EXPECT_EQ(m_sink.size(), 4U);
    const std::vector<StoredLogRecord> records = m_sink.records();
    ASSERT_EQ(records.size(), 4U);
    for (std::size_t index = 0; index < records.size(); ++index)
    {
        EXPECT_EQ(records[index].text, std::format("record {}", 6 + index));
    }
    m_sink.clear();
    EXPECT_EQ(m_sink.size(), 0U);
    EXPECT_TRUE(m_sink.records().empty());
}

TEST_F(LogTest, LongTextsAreCutAtTheCapacityWithoutSplittingACharacter)
{
    // An ASCII text one byte too long is cut at the capacity; one whose last character (€, three bytes) starts one byte
    // before the capacity loses that character whole.
    const std::string long_text = "a" + std::string(LOG_MESSAGE_CAPACITY, 'b');
    log_message(LogSeverity::INFORMATION, "test", "{}", long_text);
    const std::string split = std::string(LOG_MESSAGE_CAPACITY - 1, 'c') + "€";
    log_message(LogSeverity::INFORMATION, "test", "{}", split);
    EXPECT_EQ(complete_characters("ab€"), 5U);
    EXPECT_EQ(complete_characters(std::string_view{"ab€"}.substr(0, 4)), 2U);
    EXPECT_EQ(complete_characters(""), 0U);
    const std::vector<StoredLogRecord> records = m_sink.records();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].text.size(), LOG_MESSAGE_CAPACITY);
    EXPECT_EQ(records[0].text, long_text.substr(0, LOG_MESSAGE_CAPACITY));
    EXPECT_EQ(records[1].text, std::string(LOG_MESSAGE_CAPACITY - 1, 'c')) << "the partial euro sign is dropped";
}

TEST_F(LogTest, SeveralThreadsLogAtOnce)
{
    MemoryLogSink sink{1000};
    set_log_sink(&sink);
    {
        std::vector<std::jthread> threads;
        for (int thread = 0; thread < 8; ++thread)
        {
            threads.emplace_back([thread] {
                for (int index = 0; index < 100; ++index)
                {
                    log_message(LogSeverity::INFORMATION, "test", "thread {} record {}", thread, index);
                }
            });
        }
    }
    EXPECT_EQ(sink.written(), 800U);
    std::map<std::string, int> seen;
    for (const StoredLogRecord& record : sink.records())
    {
        ++seen[record.text];
    }
    EXPECT_EQ(seen.size(), 800U) << "every record whole and once";
}

TEST(LogDefaultsTest, WithoutASinkRecordsGoToTheStandardErrorSink)
{
    set_log_sink(nullptr);
    EXPECT_NE(dynamic_cast<StandardErrorLogSink*>(&log_sink()), nullptr);
    EXPECT_EQ(log_severity(), DEFAULT_LOG_SEVERITY);
    EXPECT_EQ(DEFAULT_LOG_SEVERITY, LogSeverity::WARNING);
}

} // namespace
