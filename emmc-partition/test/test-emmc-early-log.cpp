// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

#include "../early_log_queue.hpp"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using emmc::early_log::LogRecordFn;
using emmc::early_log::ReplayResult;

std::string readAll(const std::filesystem::path& p)
{
    std::ifstream f(p);
    return {std::istreambuf_iterator<char>(f), {}};
}

// Test fixture: a private scratch directory that is removed afterwards.
class EarlyLogTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        dir = std::filesystem::temp_directory_path() /
              ("test-emmc-early-log-" + std::to_string(::getpid()) + "-" +
               ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        queue = dir / "queue";
    }

    void TearDown() override
    {
        std::filesystem::remove_all(dir);
    }

    std::filesystem::path dir;
    std::filesystem::path queue;
};

// Logger that accepts every record and remembers the calls in order.
LogRecordFn recordingLogger(
    std::vector<std::pair<std::string, std::string>>& seen,
    std::vector<bool> accept = {})
{
    return
        [&seen, accept](const std::string& level, const std::string& message) {
            seen.emplace_back(level, message);
            size_t i = seen.size() - 1;
            return i < accept.size() ? accept[i] : true;
        };
}

TEST(EarlyLogParse, SplitsLevelFromMessage)
{
    auto [level, message] = emmc::early_log::parseRecord("Debug\tfoo bar");
    EXPECT_EQ(level, "Debug");
    EXPECT_EQ(message, "foo bar");
}

TEST(EarlyLogParse, LineWithoutTabIsLevelOnly)
{
    auto [level, message] = emmc::early_log::parseRecord("Debug");
    EXPECT_EQ(level, "Debug");
    EXPECT_EQ(message, "");
}

TEST(EarlyLogParse, EmptyLineHoldsNoRecord)
{
    auto [level, message] = emmc::early_log::parseRecord("");
    EXPECT_TRUE(level.empty());
    EXPECT_TRUE(message.empty());
}

TEST(EarlyLogParse, IgnoresTabsAtEitherEnd)
{
    auto [level, message] = emmc::early_log::parseRecord("\tError\tmsg\t");
    EXPECT_EQ(level, "Error");
    EXPECT_EQ(message, "msg");
}

TEST(EarlyLogParse, SplitLinesKeepsOrder)
{
    auto lines = emmc::early_log::splitLines("a\nb\n\nc");
    ASSERT_EQ(lines.size(), 4u);
    EXPECT_EQ(lines[0], "a");
    EXPECT_EQ(lines[1], "b");
    EXPECT_EQ(lines[2], "");
    EXPECT_EQ(lines[3], "c");
}

TEST_F(EarlyLogTest, ReplayLogsEveryRecordInOrder)
{
    std::vector<std::pair<std::string, std::string>> seen;
    auto result = emmc::early_log::replayRecords(
        "Debug\tone\n\nError\ttwo\n", recordingLogger(seen), queue.string());

    EXPECT_EQ(result, ReplayResult::Logged);
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[0],
              std::make_pair(std::string("Debug"), std::string("one")));
    EXPECT_EQ(seen[1],
              std::make_pair(std::string("Error"), std::string("two")));
    EXPECT_FALSE(std::filesystem::exists(queue));
}

TEST_F(EarlyLogTest, RejectionRequeuesFromFirstRejectedRecord)
{
    std::vector<std::pair<std::string, std::string>> seen;
    // The second record is rejected; the third must not be attempted.
    auto result = emmc::early_log::replayRecords(
        "Debug\tone\nError\ttwo\nInfo\tthree\n",
        recordingLogger(seen, {true, false}), queue.string());

    EXPECT_EQ(result, ReplayResult::Requeued);
    EXPECT_EQ(seen.size(), 2u);
    EXPECT_EQ(readAll(queue), "Error\ttwo\nInfo\tthree\n");
}

TEST_F(EarlyLogTest, RequeueAppendsToExistingQueue)
{
    std::ofstream(queue) << "Info\tearlier\n";
    std::vector<std::pair<std::string, std::string>> seen;
    auto result = emmc::early_log::replayRecords(
        "Error\ttwo\n", recordingLogger(seen, {false}), queue.string());

    EXPECT_EQ(result, ReplayResult::Requeued);
    EXPECT_EQ(readAll(queue), "Info\tearlier\nError\ttwo\n");
}

TEST_F(EarlyLogTest, RecordsAfterRejectionAreNotLoggedAgain)
{
    std::vector<std::pair<std::string, std::string>> seen;
    emmc::early_log::replayRecords("A\t1\nB\t2\nC\t3\nD\t4\n",
                                   recordingLogger(seen, {true, false}),
                                   queue.string());
    // Records 3 and 4 were never offered to the logger.
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[1].second, "2");
}

TEST_F(EarlyLogTest, RequeueFailureIsReported)
{
    std::vector<std::pair<std::string, std::string>> seen;
    auto unwritable = (dir / "missing-dir" / "queue").string();
    auto result = emmc::early_log::replayRecords(
        "Error\ttwo\n", recordingLogger(seen, {false}), unwritable);

    EXPECT_EQ(result, ReplayResult::RequeueFailed);
}

TEST_F(EarlyLogTest, AppendWritesWholeBuffer)
{
    std::string big(100000, 'x');
    ASSERT_TRUE(emmc::early_log::appendToFile(queue.string(), big));
    EXPECT_EQ(readAll(queue), big);
}

} // namespace
