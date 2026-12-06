#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "thermolog/protocol/record_codec.hpp"
#include "thermolog/storage/file_system.hpp"
#include "thermolog/storage/journal_format.hpp"

namespace thermolog {

struct JournalConfig {
    std::string root;
    std::string device_id;
    std::uint64_t boot_id = 0;

    // Segments are rotated at this size. ~1 MiB holds ~7400 frames (~12 min).
    std::size_t segment_max_bytes = 1U << 20;

    // Hard limit on spool size. Appends that would exceed it are refused; the
    // journal never overwrites unacknowledged records.
    std::uint64_t capacity_bytes = 256ULL << 20;

    // Durability batch: buffered records are written and fsync'ed after this
    // many appends (and whenever flush() is called). Records still in the
    // buffer are lost on sudden power loss; see docs/persistent-storage.md.
    std::uint32_t flush_every_records = 10;
};

enum class AppendStatus {
    Ok,
    StorageFull,   // Capacity reached; record dropped, gap reported later.
    BufferFull,    // Media writes failing and the write buffer is exhausted.
    OutOfOrder,    // Sequence at or below one already appended for this boot.
    NotOpen,
};

const char* to_string(AppendStatus status);

struct SegmentInfo {
    std::uint64_t index = 0;
    std::uint64_t boot_id = 0;
    std::uint64_t first_sequence = 0;
    std::uint64_t end_sequence = 0;  // One past the last covered sequence.
    std::uint32_t records = 0;
    std::uint64_t durable_bytes = 0;  // Bytes known to be on media (incl. header).
    bool has_records = false;
};

struct JournalStats {
    std::uint64_t capacity_bytes = 0;
    std::uint64_t used_bytes = 0;  // Durable segment bytes + buffered bytes.
    std::uint32_t segments = 0;
    std::uint64_t records_appended = 0;
    std::uint64_t frames_appended = 0;
    std::uint64_t gaps_written = 0;
    std::uint64_t records_dropped_full = 0;
    std::uint64_t records_dropped_io = 0;
    std::uint64_t flushes = 0;
    std::uint64_t io_errors = 0;
    std::uint64_t recovered_tail_bytes = 0;   // Torn bytes truncated at open().
    std::uint64_t corrupt_bytes_skipped = 0;  // Unreadable bytes inside segments.
    std::uint32_t buffered_records = 0;
};

// Durable, append-only, segmented store-and-forward spool for one device.
//
// Thread safety: all public methods lock an internal mutex. On the ESP32 the
// storage task appends while the MQTT task reads and acknowledges.
class PersistentJournal {
public:
    explicit PersistentJournal(JournalConfig config);
    ~PersistentJournal();

    PersistentJournal(const PersistentJournal&) = delete;
    PersistentJournal& operator=(const PersistentJournal&) = delete;

    // Creates directories, scans and repairs existing segments (truncating a
    // torn trailing entry), and loads the acknowledgment checkpoint.
    bool open(std::string& error);

    // Appends a record of the current boot. A jump in the sequence number is
    // turned into an explicit GapRecord written ahead of the record, using
    // the reason of the most recent drop (QueueOverflow if none).
    AppendStatus append(const Record& record);

    // Writes buffered records and fsyncs them. Records become visible to
    // readers only after a successful flush (durable before transmit).
    bool flush();

    JournalStats stats() const;
    std::vector<SegmentInfo> segments() const;
    const JournalConfig& config() const { return config_; }

private:
    struct ActiveSegment {
        fs::File file;
        std::uint64_t index = 0;
        std::size_t segment_slot = 0;  // Position in segments_.
        bool broken = false;
    };

    std::string segments_dir() const { return fs::join(config_.root, "segments"); }
    std::string meta_dir() const { return fs::join(config_.root, "meta"); }
    std::string segment_path(std::uint64_t index) const {
        return fs::join(segments_dir(), segment_file_name(index));
    }

    bool scan_segment(std::uint64_t index, std::string& error);
    bool open_new_segment();
    bool flush_locked();
    AppendStatus append_encoded_locked(const std::uint8_t* record, std::size_t length,
                                       const Record& decoded);
    std::uint64_t used_bytes_locked() const;

    JournalConfig config_;
    mutable std::mutex mutex_;
    bool open_ = false;

    std::vector<SegmentInfo> segments_;  // Ordered by index.
    std::uint64_t next_segment_index_ = 1;
    ActiveSegment active_;
    bool has_active_ = false;

    std::vector<std::uint8_t> write_buffer_;
    std::size_t write_buffer_limit_ = 0;
    std::uint32_t buffered_records_ = 0;
    // Sequence span covered by buffered records, applied to the segment on flush.
    std::uint64_t buffered_first_sequence_ = 0;
    std::uint64_t buffered_end_sequence_ = 0;

    std::uint64_t expected_next_sequence_ = 0;
    GapReason pending_gap_reason_ = GapReason::QueueOverflow;

    JournalStats stats_;
};

}  // namespace thermolog
