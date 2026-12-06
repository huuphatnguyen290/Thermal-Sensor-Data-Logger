#include "thermolog/storage/persistent_journal.hpp"

#include <filesystem>
#include <fstream>

#include <gtest/gtest.h>

#include "support/frames.hpp"
#include "support/temp_dir.hpp"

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

// Drains every unacknowledged record from a fresh cursor.
std::vector<StoredRecord> drain(PersistentJournal& journal, std::size_t batch = 7) {
    std::vector<StoredRecord> all;
    ReplayCursor cursor;
    while (journal.read_unacknowledged(cursor, batch, all) > 0) {
    }
    return all;
}

TEST(PersistentJournal, ReplaysDurableRecordsInOrderAcrossSegments) {
    TempDir dir;
    PersistentJournal journal(config_for(dir));
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    for (std::uint64_t s = 0; s < 45; ++s) {
        ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
    }
    // Records still in the write buffer are not yet durable, so not replayable.
    EXPECT_EQ(drain(journal).size(), 45U - journal.stats().buffered_records);
    ASSERT_TRUE(journal.flush());
    const auto records = drain(journal);
    ASSERT_EQ(records.size(), 45U);
    for (std::uint64_t s = 0; s < 45; ++s) {
        EXPECT_EQ(records[s].record.frame, make_frame(s));
        EXPECT_EQ(records[s].boot_id, 0xB007U);
        // The raw bytes are the original encoding and decode to the same frame.
        Record decoded;
        ASSERT_EQ(decode_record(records[s].raw, records[s].raw_length, decoded).error,
                  DecodeError::None);
        EXPECT_EQ(decoded.frame, records[s].record.frame);
    }
}

TEST(PersistentJournal, AcknowledgmentReclaimsSegmentsAndSkipsAckedRecords) {
    TempDir dir;
    PersistentJournal journal(config_for(dir));
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    for (std::uint64_t s = 0; s < 45; ++s) {
        ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
    }
    ASSERT_TRUE(journal.flush());
    ASSERT_EQ(journal.segments().size(), 3U);

    // Backend committed 0..24: segment 1 (0..19) is reclaimed, segment 2 is
    // partially acknowledged.
    EXPECT_TRUE(journal.acknowledge(0xB007, 25));
    EXPECT_EQ(journal.segments().size(), 2U);
    EXPECT_EQ(journal.stats().segments_reclaimed, 1U);
    const auto rest = drain(journal);
    ASSERT_EQ(rest.size(), 20U);
    EXPECT_EQ(rest.front().record.frame.sequence, 25U);

    const auto pending = journal.pending();
    EXPECT_TRUE(pending.has_pending);
    EXPECT_EQ(pending.oldest_sequence, 25U);
    EXPECT_EQ(pending.pending_sequences, 20U);

    // Stale, duplicate and unknown-boot acks are ignored.
    EXPECT_FALSE(journal.acknowledge(0xB007, 10));
    EXPECT_FALSE(journal.acknowledge(0xB007, 25));
    EXPECT_FALSE(journal.acknowledge(0xDEAD, 1000));

    // The active segment is never deleted, even when fully acknowledged.
    EXPECT_TRUE(journal.acknowledge(0xB007, 45));
    EXPECT_EQ(journal.segments().size(), 1U);
    EXPECT_FALSE(journal.pending().has_pending);
    EXPECT_TRUE(drain(journal).empty());
}

TEST(PersistentJournal, CheckpointSurvivesRestartAndNewBootReplaysOldBootFirst) {
    TempDir dir;
    {
        PersistentJournal journal(config_for(dir, 0xAAAA));
        std::string error;
        ASSERT_TRUE(journal.open(error)) << error;
        for (std::uint64_t s = 0; s < 30; ++s) {
            ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
        }
        ASSERT_TRUE(journal.flush());
        ASSERT_TRUE(journal.acknowledge(0xAAAA, 12));
    }
    // Device reboots with a new boot id and keeps acquiring.
    PersistentJournal journal(config_for(dir, 0xBBBB));
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    EXPECT_EQ(journal.acknowledged_through(0xAAAA), 12U);
    for (std::uint64_t s = 0; s < 5; ++s) {
        ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
    }
    ASSERT_TRUE(journal.flush());

    ReplayCursor cursor;
    std::vector<StoredRecord> batch;
    // First batch: remaining frames of the old boot only (12..29), never mixed.
    ASSERT_EQ(journal.read_unacknowledged(cursor, 100, batch), 18U);
    for (const auto& r : batch) {
        EXPECT_EQ(r.boot_id, 0xAAAAU);
    }
    EXPECT_EQ(batch.front().record.frame.sequence, 12U);
    batch.clear();
    ASSERT_EQ(journal.read_unacknowledged(cursor, 100, batch), 5U);
    EXPECT_EQ(batch.front().boot_id, 0xBBBBU);

    // Acknowledging the old boot completely reclaims its segments and drops
    // it from the checkpoint.
    ASSERT_TRUE(journal.acknowledge(0xAAAA, 30));
    for (const auto& seg : journal.segments()) {
        EXPECT_EQ(seg.boot_id, 0xBBBBU);
    }
}

TEST(PersistentJournal, TornCheckpointSlotFallsBackToPreviousGeneration) {
    TempDir dir;
    const auto cfg = config_for(dir);
    {
        PersistentJournal journal(cfg);
        std::string error;
        ASSERT_TRUE(journal.open(error)) << error;
        for (std::uint64_t s = 0; s < 10; ++s) {
            ASSERT_EQ(journal.append(Record::of(make_frame(s))), AppendStatus::Ok);
        }
        ASSERT_TRUE(journal.flush());
        ASSERT_TRUE(journal.acknowledge(cfg.boot_id, 4));  // generation 1 -> slot a
        ASSERT_TRUE(journal.acknowledge(cfg.boot_id, 7));  // generation 2 -> slot b
    }
    // Power lost while slot b was being rewritten.
    std::filesystem::resize_file(cfg.root + "/meta/ckpt-b.bin", 9);
    PersistentJournal journal(cfg);
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    // Falls back to generation 1: frames 4..6 are re-sent (safe duplicates),
    // nothing unacknowledged is skipped.
    EXPECT_EQ(journal.acknowledged_through(cfg.boot_id), 4U);
}

TEST(PersistentJournal, StorageFullRecoversAfterAcknowledgmentWithStorageFullGap) {
    TempDir dir;
    auto cfg = config_for(dir);
    cfg.segment_max_bytes = kSegmentHeaderSize + 4 * kFrameEntry;
    cfg.capacity_bytes = 3 * (kSegmentHeaderSize + 4 * kFrameEntry);
    cfg.flush_every_records = 1;
    PersistentJournal journal(cfg);
    std::string error;
    ASSERT_TRUE(journal.open(error)) << error;
    std::uint64_t seq = 0;
    while (journal.append(Record::of(make_frame(seq))) == AppendStatus::Ok) {
        ++seq;
    }
    const std::uint64_t stored = seq;  // first refused sequence
    EXPECT_GT(stored, 8U);
    EXPECT_EQ(journal.append(Record::of(make_frame(seq + 1))), AppendStatus::StorageFull);

    // Backend catches up; space is reclaimed and appends resume.
    ASSERT_TRUE(journal.acknowledge(cfg.boot_id, stored));
    ASSERT_EQ(journal.append(Record::of(make_frame(seq + 2))), AppendStatus::Ok);
    ASSERT_TRUE(journal.flush());

    const auto records = drain(journal);
    ASSERT_EQ(records.size(), 2U);
    ASSERT_EQ(records[0].record.type, RecordType::Gap);
    EXPECT_EQ(records[0].record.gap.first_sequence, stored);
    EXPECT_EQ(records[0].record.gap.count, 2U);
    EXPECT_EQ(records[0].record.gap.reason, GapReason::StorageFull);
    EXPECT_EQ(records[1].record.frame.sequence, seq + 2);
}

}  // namespace
}  // namespace thermolog
