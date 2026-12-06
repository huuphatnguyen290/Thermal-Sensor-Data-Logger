#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace thermolog::fs {

// Thin POSIX/stdio helpers. The same calls are provided by newlib + the VFS
// layer on ESP-IDF (FATFS on SD card) and by the host C library, so the
// journal code is identical on both.

bool make_directories(const std::string& path);
bool list_directory(const std::string& path, std::vector<std::string>& names);
bool file_size(const std::string& path, std::uint64_t& size);
bool remove_file(const std::string& path);
bool rename_file(const std::string& from, const std::string& to);
bool truncate_file(const std::string& path, std::uint64_t size);
bool read_file(const std::string& path, std::vector<std::uint8_t>& data);
// Writes the whole buffer and fsyncs before returning.
bool write_file_durable(const std::string& path, const std::uint8_t* data, std::size_t length);

// Flushes stdio buffers and asks the OS / filesystem to commit to media.
bool sync_file(std::FILE* file);

std::string join(const std::string& a, const std::string& b);

// RAII owner of a FILE*.
class File {
public:
    File() = default;
    File(const std::string& path, const char* mode) : file_(std::fopen(path.c_str(), mode)) {}
    ~File() { close(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&& other) noexcept : file_(other.file_) { other.file_ = nullptr; }
    File& operator=(File&& other) noexcept {
        if (this != &other) {
            close();
            file_ = other.file_;
            other.file_ = nullptr;
        }
        return *this;
    }

    explicit operator bool() const { return file_ != nullptr; }
    std::FILE* get() const { return file_; }
    bool close() {
        const bool ok = file_ == nullptr || std::fclose(file_) == 0;
        file_ = nullptr;
        return ok;
    }

private:
    std::FILE* file_ = nullptr;
};

}  // namespace thermolog::fs
