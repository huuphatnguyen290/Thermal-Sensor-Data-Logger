#include "thermolog/storage/persistent_journal.hpp"

#include <algorithm>

#include "thermolog/protocol/identity.hpp"
#include "thermolog/storage/segment_scanner.hpp"

namespace thermolog {

const char* to_string(AppendStatus status) {
    switch (status) {
        case AppendStatus::Ok:
            return "ok";
        case AppendStatus::StorageFull:
            return "storage_full";
        case AppendStatus::BufferFull:
            return "buffer_full";
        case AppendStatus::OutOfOrder:
            return "out_of_order";
        case AppendStatus::NotOpen:
            return "not_open";
    }
    return "unknown";
}

PersistentJournal::PersistentJournal(JournalConfig config) : config_(std::move(config)) {
    config_.flush_every_records = std::max<std::uint32_t>(1, config_.flush_every_records);
    // Room for one full durability batch plus slack while media writes fail.
    write_buffer_limit_ =
        static_cast<std::size_t>(config_.flush_every_records) * 4 * kMaxEntrySize;
    write_buffer_.reserve(write_buffer_limit_);
}

PersistentJournal::~PersistentJournal() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (open_) {
        flush_locked();
    }
}

bool PersistentJournal::open(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!is_valid_device_id(config_.device_id)) {
        error = "invalid device id";
        return false;
    }
    if (config_.root.empty() ||
        config_.segment_max_bytes < kSegmentHeaderSize + 2 * kMaxEntrySize) {
        error = "invalid journal configuration";
        return false;
    }
    if (!fs::make_directories(segments_dir()) || !fs::make_directories(meta_dir())) {
        error = "cannot create journal directories under " + config_.root;
        return false;
    }

    std::vector<std::string> names;
    if (!fs::list_directory(segments_dir(), names)) {
        error = "cannot list " + segments_dir();
        return false;
    }
    std::vector<std::uint64_t> indices;
    for (const auto& name : names) {
        std::uint64_t index = 0;
        if (parse_segment_file_name(name, index)) {
            indices.push_back(index);
        }
    }
    std::sort(indices.begin(), indices.end());

    segments_.clear();
    for (std::size_t i = 0; i < indices.size(); ++i) {
        if (!scan_segment(indices[i], error)) {
            return false;
        }
    }
    next_segment_index_ = indices.empty() ? 1 : indices.back() + 1;

    // Reopening within the same boot (e.g. after a storage remount) continues
    // the sequence; a new boot starts at 0.
    expected_next_sequence_ = 0;
    for (const auto& seg : segments_) {
        if (seg.boot_id == config_.boot_id && seg.has_records) {
            expected_next_sequence_ = std::max(expected_next_sequence_, seg.end_sequence);
        }
    }
    open_ = true;
    return true;
}

bool PersistentJournal::scan_segment(std::uint64_t index, std::string& error) {
    const std::string path = segment_path(index);
    std::uint64_t size = 0;
    if (!fs::file_size(path, size)) {
        error = "cannot stat " + path;
        return false;
    }
    fs::File file(path, "rb");
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    std::uint8_t header_bytes[kSegmentHeaderSize];
    const std::size_t got = std::fread(header_bytes, 1, sizeof(header_bytes), file.get());
    SegmentHeader header;
    if (got < kSegmentHeaderSize ||
        decode_segment_header(header_bytes, got, header) != DecodeError::None ||
        header.segment_index != index || header.device_id != config_.device_id) {
        // A segment whose header never made it to media holds no records.
        // Anything else is kept aside for inspection rather than deleted.
        file.close();
        stats_.corrupt_bytes_skipped += size;
        if (size < kSegmentHeaderSize) {
            fs::remove_file(path);
        } else {
            fs::rename_file(path, path + ".corrupt");
        }
        return true;
    }

    SegmentInfo info;
    info.index = index;
    info.boot_id = header.boot_id;
    SegmentScanner scanner(file.get(), kSegmentHeaderSize, size);
    Record record;
    std::uint8_t raw[kMaxRecordSize];
    std::size_t raw_length = 0;
    std::uint64_t offset = 0;
    while (true) {
        const auto step = scanner.next(record, raw, raw_length, offset);
        if (step == SegmentScanner::Step::Error) {
            error = "read error in " + path;
            return false;
        }
        if (step == SegmentScanner::Step::End) {
            break;
        }
        if (!info.has_records) {
            info.first_sequence = record.first_sequence();
            info.has_records = true;
        }
        info.end_sequence = std::max(info.end_sequence, record.end_sequence());
        ++info.records;
    }
    file.close();
    stats_.corrupt_bytes_skipped += scanner.skipped_bytes();
    if (scanner.tail_bytes() > 0) {
        // Torn trailing entry from an interrupted write: cut it off so new
        // appends (if this segment were reopened) start on a clean boundary.
        if (!fs::truncate_file(path, scanner.valid_end())) {
            error = "cannot truncate torn tail of " + path;
            return false;
        }
        stats_.recovered_tail_bytes += scanner.tail_bytes();
    }
    info.durable_bytes = scanner.valid_end();
    segments_.push_back(info);
    return true;
}

bool PersistentJournal::open_new_segment() {
    if (has_active_) {
        active_.file.close();
        has_active_ = false;
    }
    const std::uint64_t index = next_segment_index_++;
    SegmentHeader header{index, config_.boot_id, config_.device_id};
    std::uint8_t bytes[kSegmentHeaderSize];
    if (!encode_segment_header(header, bytes)) {
        return false;
    }
    fs::File file(segment_path(index), "wb");
    if (!file || std::fwrite(bytes, 1, sizeof(bytes), file.get()) != sizeof(bytes) ||
        !fs::sync_file(file.get())) {
        ++stats_.io_errors;
        return false;
    }
    SegmentInfo info;
    info.index = index;
    info.boot_id = config_.boot_id;
    info.durable_bytes = kSegmentHeaderSize;
    segments_.push_back(info);

    active_.file = std::move(file);
    active_.index = index;
    active_.segment_slot = segments_.size() - 1;
    active_.broken = false;
    has_active_ = true;
    return true;
}

std::uint64_t PersistentJournal::used_bytes_locked() const {
    std::uint64_t used = write_buffer_.size();
    for (const auto& seg : segments_) {
        used += seg.durable_bytes;
    }
    return used;
}

AppendStatus PersistentJournal::append(const Record& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        return AppendStatus::NotOpen;
    }
    std::uint8_t raw[kMaxRecordSize];
    const std::size_t length = encode_record(record, raw, sizeof(raw));
    if (length == 0) {
        return AppendStatus::OutOfOrder;
    }
    return append_encoded_locked(raw, length, record);
}

AppendStatus PersistentJournal::append_encoded_locked(const std::uint8_t* raw, std::size_t length,
                                                      const Record& record) {
    const std::uint64_t first = record.first_sequence();
    if (first < expected_next_sequence_) {
        return AppendStatus::OutOfOrder;
    }

    // Frames that never reached the journal (queue overflow, storage full or
    // failed writes) become an explicit gap ahead of the next stored record.
    std::uint8_t gap_raw[kMaxRecordSize];
    std::size_t gap_length = 0;
    if (first > expected_next_sequence_) {
        const std::uint64_t missing = first - expected_next_sequence_;
        GapRecord gap{expected_next_sequence_,
                      static_cast<std::uint32_t>(std::min<std::uint64_t>(missing, 0xFFFFFFFFU)),
                      pending_gap_reason_};
        gap_length = encode_gap(gap, gap_raw, sizeof(gap_raw));
    }

    const std::size_t needed =
        length + kEntryOverhead + (gap_length > 0 ? gap_length + kEntryOverhead : 0);

    // Rotate when the segment the buffer will be flushed into cannot take
    // this record as well.
    const bool active_usable = has_active_ && !active_.broken;
    const std::uint64_t current_size =
        active_usable ? segments_[active_.segment_slot].durable_bytes : kSegmentHeaderSize;
    const bool rotate =
        current_size + write_buffer_.size() + needed > config_.segment_max_bytes &&
        (active_usable || !write_buffer_.empty());
    const std::uint64_t new_segment_cost =
        (!active_usable ? kSegmentHeaderSize : 0) + (rotate ? kSegmentHeaderSize : 0);

    if (used_bytes_locked() + needed + new_segment_cost > config_.capacity_bytes) {
        ++stats_.records_dropped_full;
        pending_gap_reason_ = GapReason::StorageFull;
        return AppendStatus::StorageFull;
    }
    if (write_buffer_.size() + needed > write_buffer_limit_) {
        ++stats_.records_dropped_io;
        pending_gap_reason_ = GapReason::StorageError;
        return AppendStatus::BufferFull;
    }
    if (rotate) {
        flush_locked();
        if (!open_new_segment()) {
            // Keep the record buffered; the next flush retries on a fresh segment.
            active_.broken = true;
        }
    }

    auto push_entry = [this](const std::uint8_t* rec, std::size_t rec_len) {
        const std::size_t offset = write_buffer_.size();
        write_buffer_.resize(offset + rec_len + kEntryOverhead);
        encode_entry(rec, rec_len, write_buffer_.data() + offset, rec_len + kEntryOverhead);
        if (buffered_records_ == 0) {
            buffered_first_sequence_ = expected_next_sequence_;
        }
        ++buffered_records_;
        ++stats_.records_appended;
    };
    if (gap_length > 0) {
        push_entry(gap_raw, gap_length);
        ++stats_.gaps_written;
    }
    push_entry(raw, length);
    if (record.type == RecordType::Frame) {
        ++stats_.frames_appended;
    } else {
        ++stats_.gaps_written;
    }
    expected_next_sequence_ = record.end_sequence();
    buffered_end_sequence_ = expected_next_sequence_;
    pending_gap_reason_ = GapReason::QueueOverflow;

    if (buffered_records_ >= config_.flush_every_records) {
        flush_locked();
    }
    return AppendStatus::Ok;
}

bool PersistentJournal::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_ && flush_locked();
}

bool PersistentJournal::flush_locked() {
    if (write_buffer_.empty()) {
        return true;
    }
    if (!has_active_ || active_.broken) {
        if (!open_new_segment()) {
            return false;
        }
    }
    std::FILE* f = active_.file.get();
    if (std::fwrite(write_buffer_.data(), 1, write_buffer_.size(), f) != write_buffer_.size() ||
        !fs::sync_file(f)) {
        // Whatever reached the file is past durable_bytes and will be treated
        // as a torn tail at the next open(). Retry on a new segment next time.
        ++stats_.io_errors;
        active_.broken = true;
        active_.file.close();
        return false;
    }
    SegmentInfo& seg = segments_[active_.segment_slot];
    seg.durable_bytes += write_buffer_.size();
    if (!seg.has_records) {
        seg.first_sequence = buffered_first_sequence_;
        seg.has_records = true;
    }
    seg.end_sequence = std::max(seg.end_sequence, buffered_end_sequence_);
    seg.records += buffered_records_;
    write_buffer_.clear();
    buffered_records_ = 0;
    ++stats_.flushes;
    return true;
}

JournalStats PersistentJournal::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    JournalStats s = stats_;
    s.capacity_bytes = config_.capacity_bytes;
    s.used_bytes = used_bytes_locked();
    s.segments = static_cast<std::uint32_t>(segments_.size());
    s.buffered_records = buffered_records_;
    return s;
}

std::vector<SegmentInfo> PersistentJournal::segments() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return segments_;
}

}  // namespace thermolog
