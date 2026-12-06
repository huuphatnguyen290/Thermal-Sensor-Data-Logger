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
    load_checkpoint();
    reclaim_acknowledged();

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
    const SegmentInfo* active_info =
        has_active_ && !active_.broken ? find_segment(active_.index) : nullptr;
    const bool active_usable = active_info != nullptr;
    const std::uint64_t current_size =
        active_usable ? active_info->durable_bytes : kSegmentHeaderSize;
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
    // The active segment is always registered in segments_; if that invariant
    // were ever broken, fail the flush (data stays buffered) instead of
    // writing bytes that no segment accounts for.
    SegmentInfo* seg = find_segment(active_.index);
    if (seg == nullptr) {
        ++stats_.io_errors;
        active_.broken = true;
        return false;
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
    seg->durable_bytes += write_buffer_.size();
    if (!seg->has_records) {
        seg->first_sequence = buffered_first_sequence_;
        seg->has_records = true;
    }
    seg->end_sequence = std::max(seg->end_sequence, buffered_end_sequence_);
    seg->records += buffered_records_;
    write_buffer_.clear();
    buffered_records_ = 0;
    ++stats_.flushes;
    return true;
}

SegmentInfo* PersistentJournal::find_segment(std::uint64_t index) {
    for (auto& seg : segments_) {
        if (seg.index == index) {
            return &seg;
        }
    }
    return nullptr;
}

std::uint64_t PersistentJournal::acked_locked(std::uint64_t boot_id) const {
    const auto it = acked_.find(boot_id);
    return it == acked_.end() ? 0 : it->second;
}

std::uint64_t PersistentJournal::acknowledged_through(std::uint64_t boot_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return acked_locked(boot_id);
}

std::size_t PersistentJournal::read_unacknowledged(ReplayCursor& cursor, std::size_t max_records,
                                                   std::vector<StoredRecord>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_ || max_records == 0) {
        return 0;
    }
    std::size_t added = 0;
    std::uint64_t batch_boot = 0;
    for (const SegmentInfo& seg : segments_) {
        if (cursor.valid && seg.index < cursor.segment_index) {
            continue;
        }
        if (added > 0 && seg.boot_id != batch_boot) {
            break;  // One boot per batch.
        }
        std::uint64_t start = kSegmentHeaderSize;
        if (cursor.valid && seg.index == cursor.segment_index) {
            start = std::max<std::uint64_t>(cursor.offset, kSegmentHeaderSize);
        }
        const std::uint64_t acked = acked_locked(seg.boot_id);
        if (start >= seg.durable_bytes || !seg.has_records || seg.end_sequence <= acked) {
            cursor = {seg.index, seg.durable_bytes, true};
            continue;
        }
        fs::File file(segment_path(seg.index), "rb");
        if (!file) {
            ++stats_.io_errors;
            break;
        }
        SegmentScanner scanner(file.get(), start, seg.durable_bytes);
        StoredRecord stored;
        std::uint64_t offset = 0;
        bool batch_full = false;
        while (true) {
            const auto step =
                scanner.next(stored.record, stored.raw, stored.raw_length, offset);
            if (step != SegmentScanner::Step::Record) {
                if (step == SegmentScanner::Step::Error) {
                    ++stats_.io_errors;
                }
                break;
            }
            cursor = {seg.index, scanner.valid_end(), true};
            if (stored.record.end_sequence() <= acked) {
                continue;
            }
            stored.boot_id = seg.boot_id;
            out.push_back(stored);
            batch_boot = seg.boot_id;
            if (++added == max_records) {
                batch_full = true;
                break;
            }
        }
        if (batch_full) {
            break;
        }
        cursor = {seg.index, seg.durable_bytes, true};
    }
    return added;
}

bool PersistentJournal::acknowledge(std::uint64_t boot_id, std::uint64_t next_expected_sequence) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
        return false;
    }
    bool known = boot_id == config_.boot_id;
    for (const auto& seg : segments_) {
        known = known || seg.boot_id == boot_id;
    }
    // Ignore acknowledgments for boots this journal holds nothing for, and
    // anything that would move backwards (duplicates, reordering).
    if (!known || next_expected_sequence <= acked_locked(boot_id)) {
        return false;
    }
    acked_[boot_id] = next_expected_sequence;
    reclaim_acknowledged();
    persist_checkpoint();
    return true;
}

void PersistentJournal::reclaim_acknowledged() {
    for (auto it = segments_.begin(); it != segments_.end();) {
        const bool is_active = has_active_ && it->index == active_.index;
        const bool fully_acked = !it->has_records || it->end_sequence <= acked_locked(it->boot_id);
        if (!is_active && fully_acked) {
            if (fs::remove_file(segment_path(it->index))) {
                ++stats_.segments_reclaimed;
                it = segments_.erase(it);
                continue;
            }
            ++stats_.io_errors;
        }
        ++it;
    }
    // Forget acknowledgments of boots that no longer have any segment.
    for (auto it = acked_.begin(); it != acked_.end();) {
        const bool present =
            it->first == config_.boot_id ||
            std::any_of(segments_.begin(), segments_.end(),
                        [&](const SegmentInfo& seg) { return seg.boot_id == it->first; });
        it = present ? std::next(it) : acked_.erase(it);
    }
}

void PersistentJournal::load_checkpoint() {
    acked_.clear();
    checkpoint_generation_ = 0;
    for (const char* name : {"ckpt-a.bin", "ckpt-b.bin"}) {
        std::vector<std::uint8_t> bytes;
        Checkpoint cp;
        if (!fs::read_file(fs::join(meta_dir(), name), bytes) ||
            decode_checkpoint(bytes.data(), bytes.size(), cp) != DecodeError::None) {
            continue;  // Missing or torn slot; the other slot is still valid.
        }
        if (cp.generation >= checkpoint_generation_) {
            checkpoint_generation_ = cp.generation;
            acked_.clear();
            for (const auto& boot : cp.boots) {
                acked_[boot.boot_id] = boot.next_expected_sequence;
            }
        }
    }
}

void PersistentJournal::persist_checkpoint() {
    // Two slots written alternately: a torn write can only damage the slot
    // being written, never the previous checkpoint. FATFS cannot atomically
    // rename over an existing file, so this avoids relying on rename.
    Checkpoint cp;
    cp.generation = ++checkpoint_generation_;
    for (const auto& [boot, next] : acked_) {
        cp.boots.push_back({boot, next});
    }
    const auto bytes = encode_checkpoint(cp);
    const char* name = (cp.generation % 2 == 1) ? "ckpt-a.bin" : "ckpt-b.bin";
    if (fs::write_file_durable(fs::join(meta_dir(), name), bytes.data(), bytes.size())) {
        ++stats_.checkpoint_writes;
    } else {
        // Losing a checkpoint only causes re-sending already acknowledged
        // frames after a restart; the backend deduplicates them.
        ++stats_.checkpoint_failures;
    }
}

PendingSummary PersistentJournal::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    PendingSummary summary;
    auto account = [&](std::uint64_t boot, std::uint64_t first, std::uint64_t end,
                       std::uint64_t records) {
        const std::uint64_t start = std::max(first, acked_locked(boot));
        if (end <= start) {
            return;
        }
        if (!summary.has_pending) {
            summary.has_pending = true;
            summary.oldest_boot_id = boot;
            summary.oldest_sequence = start;
        }
        summary.pending_sequences += end - start;
        summary.pending_records += records;
    };
    for (const auto& seg : segments_) {
        if (seg.has_records) {
            account(seg.boot_id, seg.first_sequence, seg.end_sequence, seg.records);
        }
    }
    if (buffered_records_ > 0) {
        account(config_.boot_id, buffered_first_sequence_, buffered_end_sequence_,
                buffered_records_);
    }
    return summary;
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
