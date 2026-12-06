#include "thermolog/storage/segment_scanner.hpp"

#include <algorithm>
#include <cstring>

namespace thermolog {

SegmentScanner::SegmentScanner(std::FILE* file, std::uint64_t start_offset,
                               std::uint64_t end_offset)
    : file_(file), end_(end_offset), buffer_offset_(start_offset), valid_end_(start_offset) {
}

bool SegmentScanner::fill() {
    // Slide unread bytes to the front, then top up from the file.
    if (pos_ > 0) {
        std::memmove(buffer_, buffer_ + pos_, buffer_length_ - pos_);
        buffer_length_ -= pos_;
        buffer_offset_ += pos_;
        pos_ = 0;
    }
    const std::uint64_t file_pos = buffer_offset_ + buffer_length_;
    if (file_pos >= end_) {
        return true;
    }
    const std::size_t want = static_cast<std::size_t>(
        std::min<std::uint64_t>(kBufferSize - buffer_length_, end_ - file_pos));
    if (want == 0) {
        return true;
    }
    if (std::fseek(file_, static_cast<long>(file_pos), SEEK_SET) != 0) {
        return false;
    }
    const std::size_t got = std::fread(buffer_ + buffer_length_, 1, want, file_);
    buffer_length_ += got;
    // A short read before end_ means the file is shorter than expected; the
    // missing part is treated like a torn tail by the caller.
    if (got < want) {
        end_ = buffer_offset_ + buffer_length_;
        return std::ferror(file_) == 0;
    }
    return true;
}

SegmentScanner::Step SegmentScanner::next(Record& record, std::uint8_t* raw,
                                          std::size_t& raw_length, std::uint64_t& entry_offset) {
    while (true) {
        if (buffer_length_ - pos_ < kMaxEntrySize && !fill()) {
            return Step::Error;
        }
        const std::size_t available = buffer_length_ - pos_;
        if (available == 0) {
            return Step::End;
        }
        EntryView view;
        const DecodeError entry_error = decode_entry(buffer_ + pos_, available, view);
        if (entry_error == DecodeError::None) {
            const auto result = decode_record(view.record, view.record_length, record);
            if (result.error == DecodeError::None && result.consumed == view.record_length) {
                const std::uint64_t offset = buffer_offset_ + pos_;
                if (in_bad_region_) {
                    skipped_ += offset - bad_start_;
                    in_bad_region_ = false;
                }
                std::memcpy(raw, view.record, view.record_length);
                raw_length = view.record_length;
                entry_offset = offset;
                pos_ += view.entry_length;
                valid_end_ = buffer_offset_ + pos_;
                return Step::Record;
            }
        }
        if (entry_error == DecodeError::Truncated && buffer_offset_ + buffer_length_ >= end_) {
            // Incomplete entry at the very end of the range: torn tail.
            return Step::End;
        }
        // Damaged byte: remember where the bad region started and resync.
        if (!in_bad_region_) {
            in_bad_region_ = true;
            bad_start_ = buffer_offset_ + pos_;
        }
        ++pos_;
    }
}

}  // namespace thermolog
