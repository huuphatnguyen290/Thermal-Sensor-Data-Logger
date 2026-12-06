#include <gtest/gtest.h>

#include "support/frames.hpp"
#include "support/temp_dir.hpp"
#include "thermolog/backend/sqlite_repository.hpp"

namespace thermolog::backend {
namespace {

using test::make_frame;
using test::TempDir;

constexpr std::uint64_t kBoot = 0x1122334455667788ULL;

DecodedBatch batch_of(std::uint64_t first, std::uint64_t count, std::uint64_t boot = kBoot) {
    DecodedBatch b;
    b.device_id = "bench-01";
    b.boot_id = boot;
    for (std::uint64_t s = first; s < first + count; ++s) {
        b.records.push_back(Record::of(make_frame(s)));
    }
    return b;
}

std::int64_t count_rows(Database& db, const char* table) {
    Statement stmt(db, std::string("SELECT COUNT(*) FROM ") + table);
    stmt.step();
    return stmt.column_int(0);
}

class RepositoryTest : public ::testing::Test {
protected:
    TempDir dir_;
    SqliteRepository repo_{dir_.path() + "/thermolog.db"};
};

TEST_F(RepositoryTest, ConfiguresWalAndDurableSync) {
    EXPECT_EQ(repo_.database().pragma_text("journal_mode"), "wal");
    EXPECT_EQ(repo_.database().pragma_text("synchronous"), "2");  // FULL
    EXPECT_EQ(repo_.database().pragma_text("foreign_keys"), "1");
}

TEST_F(RepositoryTest, StoresFramesWithAllSixteenMeasurements) {
    const auto result = repo_.store_one(batch_of(0, 10), 1'000);
    EXPECT_EQ(result.frames_inserted, 10U);
    EXPECT_EQ(result.measurements_inserted, 160U);
    EXPECT_EQ(result.next_expected_sequence, 10U);
    EXPECT_EQ(count_rows(repo_.database(), "frames"), 10);
    EXPECT_EQ(count_rows(repo_.database(), "measurements"), 160);
    EXPECT_EQ(count_rows(repo_.database(), "devices"), 1);
    EXPECT_EQ(count_rows(repo_.database(), "sensors"), 16);

    Statement m(repo_.database(),
                "SELECT temperature_mc, status FROM measurements "
                "WHERE frame_sequence = 3 AND channel_id = 5");
    ASSERT_TRUE(m.step());
    EXPECT_EQ(m.column_int(0), make_frame(3).temperatures_mc[5]);
    EXPECT_EQ(m.column_int(1), 0);
}

TEST_F(RepositoryTest, DuplicateReplayDoesNotInflateRowCounts) {
    repo_.store_one(batch_of(0, 20), 1);
    const auto again = repo_.store_one(batch_of(5, 20), 2);  // 5..19 duplicate, 20..24 new
    EXPECT_EQ(again.frames_duplicate, 15U);
    EXPECT_EQ(again.frames_inserted, 5U);
    EXPECT_EQ(again.frames_conflicting, 0U);
    EXPECT_EQ(count_rows(repo_.database(), "frames"), 25);
    EXPECT_EQ(count_rows(repo_.database(), "measurements"), 25 * 16);
    EXPECT_EQ(again.next_expected_sequence, 25U);
}

TEST_F(RepositoryTest, ConflictingPayloadIsRecordedNotStored) {
    repo_.store_one(batch_of(0, 3), 1);
    DecodedBatch altered = batch_of(1, 1);
    altered.records[0].frame.temperatures_mc[0] += 1;
    const auto result = repo_.store_one(altered, 2);
    EXPECT_EQ(result.frames_conflicting, 1U);
    EXPECT_EQ(count_rows(repo_.database(), "frame_conflicts"), 1);
    Statement t(repo_.database(),
                "SELECT temperature_mc FROM measurements WHERE frame_sequence = 1 AND channel_id = 0");
    ASSERT_TRUE(t.step());
    EXPECT_EQ(t.column_int(0), make_frame(1).temperatures_mc[0]);  // first write wins
}

TEST_F(RepositoryTest, AckBoundaryIsContiguousAndGapAware) {
    // Frames 0..4, then 10..14 arrive (5..9 still in transit).
    EXPECT_EQ(repo_.store_one(batch_of(0, 5), 1).next_expected_sequence, 5U);
    EXPECT_EQ(repo_.store_one(batch_of(10, 5), 2).next_expected_sequence, 5U);
    // 5..7 arrive late, 8..9 are reported lost by the device.
    DecodedBatch late = batch_of(5, 3);
    late.records.push_back(Record::of(GapRecord{8, 2, GapReason::QueueOverflow}));
    const auto result = repo_.store_one(late, 3);
    EXPECT_EQ(result.gaps_inserted, 1U);
    EXPECT_EQ(result.next_expected_sequence, 15U);
    EXPECT_EQ(repo_.next_expected_sequence("bench-01", kBoot), 15U);
    // Gap replays are idempotent too.
    EXPECT_EQ(repo_.store_one(late, 4).gaps_duplicate, 1U);
}

TEST_F(RepositoryTest, BootsAreTrackedIndependently) {
    repo_.store_one(batch_of(0, 8, 0xAAAA), 1);
    repo_.store_one(batch_of(0, 3, 0xBBBB), 2);
    EXPECT_EQ(repo_.next_expected_sequence("bench-01", 0xAAAA), 8U);
    EXPECT_EQ(repo_.next_expected_sequence("bench-01", 0xBBBB), 3U);
    EXPECT_EQ(repo_.next_expected_sequence("bench-01", 0xCCCC), 0U);
    EXPECT_EQ(count_rows(repo_.database(), "frames"), 11);
}

TEST_F(RepositoryTest, MultiBatchTransactionIsAllOrNothing) {
    repo_.store_one(batch_of(0, 2), 1);
    DecodedBatch good = batch_of(2, 2);
    DecodedBatch bad = batch_of(4, 1);
    // Make the insert of frame 4 fail in the middle of the transaction, after
    // frames 2 and 3 were already written inside it.
    repo_.database().exec("CREATE TRIGGER fail_seq_4 BEFORE INSERT ON frames "
                          "WHEN NEW.frame_sequence = 4 BEGIN SELECT RAISE(ABORT, 'injected'); END");
    EXPECT_THROW(repo_.store({&good, &bad}, 2), SqliteError);
    // Nothing from the failed transaction is visible, so nothing may be acked.
    EXPECT_EQ(count_rows(repo_.database(), "frames"), 2);
    EXPECT_EQ(repo_.next_expected_sequence("bench-01", kBoot), 2U);
    repo_.database().exec("DROP TRIGGER fail_seq_4");
    EXPECT_EQ(repo_.store({&good, &bad}, 3).back().next_expected_sequence, 5U);
}

TEST_F(RepositoryTest, PreservesMissingValuesAndUnknownUtcAsNull) {
    DecodedBatch b = batch_of(0, 1);
    b.records[0].frame.temperatures_mc[7] = kNoTemperature;
    b.records[0].frame.status[7] = SensorStatus::CommunicationError;
    b.records[0].frame.utc_timestamp_us = kUtcUnknown;
    repo_.store_one(b, 1);
    Statement m(repo_.database(),
                "SELECT temperature_mc IS NULL, status FROM measurements WHERE channel_id = 7");
    ASSERT_TRUE(m.step());
    EXPECT_EQ(m.column_int(0), 1);
    EXPECT_EQ(m.column_int(1), static_cast<int>(SensorStatus::CommunicationError));
    Statement f(repo_.database(), "SELECT utc_timestamp_us IS NULL FROM frames");
    ASSERT_TRUE(f.step());
    EXPECT_EQ(f.column_int(0), 1);
}

TEST_F(RepositoryTest, SurvivesReopen) {
    const std::string path = dir_.path() + "/reopen.db";
    {
        SqliteRepository first(path);
        first.store_one(batch_of(0, 7), 1);
    }
    SqliteRepository second(path);
    EXPECT_EQ(second.next_expected_sequence("bench-01", kBoot), 7U);
    EXPECT_EQ(second.store_one(batch_of(0, 7), 2).frames_duplicate, 7U);
}

}  // namespace
}  // namespace thermolog::backend
