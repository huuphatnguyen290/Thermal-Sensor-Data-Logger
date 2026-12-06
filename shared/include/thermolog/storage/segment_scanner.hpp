#pragma once

#include <cstdint>
#include <cstdio>

#include "thermolog/protocol/record_codec.hpp"
#include "thermolog/storage/journal_format.hpp"

namespace thermolog {

// Streams the entries of one segment file through a small fixed buffer (the
// ESP32 cannot hold a 1 MiB segment in RAM).
//
// Damaged regions are skipped by resynchronising byte by byte on the next
// entry that passes both the outer entry CRC and the inner record CRC. Bytes
// after the last valid entry are reported as a torn tail, which is what an
// interrupted write or power loss mid-append leaves behind.
class SegmentScanner {
public:
    SegmentScanner(std::FILE* file, std::uint64_t start_offset, std::uint64_t end_offset);

    enum class Step {
        Record,  // `record`, `raw` and `entry_offset` describe the next valid entry.
        End,     // Clean end of the scanned range.
        Error,   // Read error from the file.
    };

    // `raw` receives the encoded record bytes (at least kMaxRecordSize).
    Step next(Record& record, std::uint8_t* raw, std::size_t& raw_length,
              std::uint64_t& entry_offset);

    // Offset just past the last valid entry returned (or the start offset).
    std::uint64_t valid_end() const { return valid_end_; }
    // Bytes skipped between valid entries (mid-segment corruption).
    std::uint64_t skipped_bytes() const { return skipped_; }
    // Bytes after the last valid entry once End is reached.
    std::uint64_t tail_bytes() const { return end_ > valid_end_ ? end_ - valid_end_ : 0; }

private:
    bool fill();

    static constexpr std::size_t kBufferSize = 4096;

    std::FILE* file_;
    std::uint64_t end_;
    std::uint64_t buffer_offset_;  // File offset of buffer_[0].
    std::size_t buffer_length_ = 0;
    std::size_t pos_ = 0;  // Position within buffer.
    std::uint64_t valid_end_;
    std::uint64_t skipped_ = 0;
    bool in_bad_region_ = false;
    std::uint64_t bad_start_ = 0;
    std::uint8_t buffer_[kBufferSize];
};

}  // namespace thermolog
