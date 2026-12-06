#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "support/frames.hpp"
#include "support/temp_dir.hpp"
#include "thermolog/storage/persistent_journal.hpp"

namespace thermolog {
namespace {

using test::make_frame;
using test::TempDir;

constexpr std::size_t kFrameEntry = kFrameRecordSize + kEntryOverhead;

JournalConfig config_for(const TempDir& dir, std::uint64_t boot = 0xB007) {
    JournalConfig c;
    c.root = dir.path() + "/spool";
    c.device_id = "test-device";
    c.boot_id = boot;
    c.segment_max_bytes = kSegmentHeaderSize + 20 * kFrameEntry;  // 20 frames per segment
    c.capacity_bytes = 1ULL << 30;
    c.flush_every_records = 5;
    return c;
}

std::string only_segment_path(const JournalConfig& c) {
    for (const auto& entry : std::filesystem::directory_iterator(c.root + "/segments")) {
        return entry.path().string();
    }
    return {};
}

TEST(PersistentJournal, AppendsFlushesAndRecoversAfterReopen) {
    TempDir dir;
    const auto cfg = config_for(dir);
    {
        PersistentJournal journal(cfg);
        std::string error;
        ASSERT_TRUE(journal.open(error)) << error;
        for (std::uint64_t s = 0; s < 12; ++s) {
            ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
        }
        // Two automatic flushes of 5; 2 records still buffered.
        auto stats = journal.stats();
        EXPECT_EQ(stats.flushes, 2U);
        EXPECT_EQ(stats.buffered_records, 2U);
        EXPECT_EQ(journal.segments().at(0).records, 10U);
        ASSERT_TRUE(journal.flush());
        EXPECT_EQ(journal.segments().at(0).records, 12U);
    }
    PersistentJournal reopened(cfg);
    std::string error;
    ASSERT_TRUE(reopened.open(error)) << error;
    const auto segs = reopened.segments();
    ASSERT_EQ(segs.size(), 1U);
    EXPECT_EQ(segs[0].records, 12U);
    EXPECT_EQ(segs[0].first_sequence, 0U);
    EXPECT_EQ(segs[0].end_sequence, 12U);
    EXPECT_EQ(segs[0].durable_bytes, kSegmentHeaderSize + 12 * kFrameEntry);
    // Same boot continues where it left off.
    EXPECT_EQ(reopened.append(Record::of(make_frame(11))), AppendStatus::OutOfOrder);
    EXPECT_EQ(reopened.append(Record::of(make_frame(12))), AppendStatus::Ok);
}

TEST(PersistentJournal, RotatesSegmentsAtConfiguredSize) {
    TempDir dir;
    PersistentJournal journal(config_for(dir));
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    for (std::uint64_t s = 0; s < 50; ++s) {
        ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
    }
    ASSERT_TRUE(journal.flush());
    const auto segs = journal.segments();
    ASSERT_EQ(segs.size(), 3U);
    EXPECT_EQ(segs[0].records, 20U);
    EXPECT_EQ(segs[1].first_sequence, 20U);
    EXPECT_EQ(segs[2].end_sequence, 50U);
    for (const auto& seg : segs) {
        EXPECT_LE(seg.durable_bytes, config_for(dir).segment_max_bytes);
    }
}

TEST(PersistentJournal, InsertsExplicitGapForSequenceJump) {
    TempDir dir;
    PersistentJournal journal(config_for(dir));
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    ASSERT_EQ(journal.append(Record::of(make_frame(0))), AppendStatus::Ok);
    // Frames 1..3 never arrived (e.g. dropped from a full queue).
    ASSERT_EQ(journal.append(Record::of(make_frame(4))), AppendStatus::Ok);
    ASSERT_TRUE(journal.flush());
    const auto stats = journal.stats();
    EXPECT_EQ(stats.gaps_written, 1U);
    EXPECT_EQ(stats.frames_appended, 2U);
    EXPECT_EQ(journal.segments().at(0).records, 3U);
    EXPECT_EQ(journal.segments().at(0).end_sequence, 5U);
}

TEST(PersistentJournal, TruncatesTornTrailingEntryOnOpen) {
    TempDir dir;
    const auto cfg = config_for(dir);
    {
        PersistentJournal journal(cfg);
        std::string error;
        ASSERT_TRUE(journal.open(error)) << error;
        for (std::uint64_t s = 0; s < 5; ++s) {
            ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
        }
    }
    // Simulate power loss halfway through writing a sixth entry.
    const std::string path = only_segment_path(cfg);
    const auto good_size = std::filesystem::file_size(path);
    {
        std::uint8_t record[kMaxRecordSize];
        std::uint8_t entry[kMaxEntrySize];
        const auto rlen = encode_frame(make_frame(5), record, sizeof(record));
        const auto elen = encode_entry(record, rlen, entry, sizeof(entry));
        std::ofstream out(path, std::ios::binary | std::ios::app);
        out.write(reinterpret_cast<const char*>(entry), static_cast<std::streamsize>(elen / 2));
    }
    PersistentJournal journal(cfg);
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    EXPECT_EQ(journal.stats().recovered_tail_bytes, kFrameEntry / 2);
    EXPECT_EQ(std::filesystem::file_size(path), good_size);
    EXPECT_EQ(journal.segments().at(0).records, 5U);
    EXPECT_EQ(journal.append(Record::of(make_frame(5))), AppendStatus::Ok);
}

TEST(PersistentJournal, SkipsCorruptedEntryInsideSegment) {
    TempDir dir;
    const auto cfg = config_for(dir);
    {
        PersistentJournal journal(cfg);
        std::string error;
        ASSERT_TRUE(journal.open(error)) << error;
        for (std::uint64_t s = 0; s < 5; ++s) {
            ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
        }
    }
    const std::string path = only_segment_path(cfg);
    {
        // Flip a byte inside the third entry's payload.
        std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(static_cast<std::streamoff>(kSegmentHeaderSize + 2 * kFrameEntry + 60));
        f.put('\x5A');
    }
    PersistentJournal journal(cfg);
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    EXPECT_EQ(journal.stats().corrupt_bytes_skipped, kFrameEntry);
    EXPECT_EQ(journal.segments().at(0).records, 4U);
    EXPECT_EQ(journal.stats().recovered_tail_bytes, 0U);
}

TEST(PersistentJournal, RefusesAppendsBeyondCapacityAndReportsGapReason) {
    TempDir dir;
    auto cfg = config_for(dir);
    cfg.capacity_bytes = kSegmentHeaderSize + 8 * kFrameEntry;
    cfg.flush_every_records = 1;
    PersistentJournal journal(cfg);
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    for (std::uint64_t s = 0; s < 8; ++s) {
        ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok) << s;
    }
    EXPECT_EQ(journal.append(Record::of(make_frame(8))), AppendStatus::StorageFull);
    EXPECT_EQ(journal.append(Record::of(make_frame(9))), AppendStatus::StorageFull);
    const auto stats = journal.stats();
    EXPECT_EQ(stats.records_dropped_full, 2U);
    EXPECT_LE(stats.used_bytes, cfg.capacity_bytes);
    // Nothing previously stored was overwritten.
    EXPECT_EQ(journal.segments().at(0).records, 8U);
}

TEST(PersistentJournal, SegmentWithTornHeaderIsDiscarded) {
    TempDir dir;
    const auto cfg = config_for(dir);
    std::filesystem::create_directories(cfg.root + "/segments");
    {
        std::ofstream out(cfg.root + "/segments/" + segment_file_name(3), std::ios::binary);
        out << "TLJ";  // creation interrupted before the header was complete
    }
    PersistentJournal journal(cfg);
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    EXPECT_TRUE(journal.segments().empty());
    ASSERT_EQ(journal.append(Record::of(make_frame(0))), AppendStatus::Ok);
    ASSERT_TRUE(journal.flush());
    EXPECT_EQ(journal.segments().at(0).index, 4U);
}

}  // namespace
}  // namespace thermolog
