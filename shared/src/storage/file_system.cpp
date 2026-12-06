#include "thermolog/storage/file_system.hpp"

#include <cerrno>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace thermolog::fs {

std::string join(const std::string& a, const std::string& b) {
    if (a.empty()) {
        return b;
    }
    if (a.back() == '/') {
        return a + b;
    }
    return a + "/" + b;
}

bool make_directories(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    std::string partial;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == std::string::npos ? path.size() : slash;
        partial = path.substr(0, end);
        if (!partial.empty()) {
            struct stat st {};
            if (::stat(partial.c_str(), &st) != 0) {
                if (::mkdir(partial.c_str(), 0755) != 0 && errno != EEXIST) {
                    return false;
                }
            } else if (!S_ISDIR(st.st_mode)) {
                return false;
            }
        }
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

bool list_directory(const std::string& path, std::vector<std::string>& names) {
    names.clear();
    DIR* dir = ::opendir(path.c_str());
    if (dir == nullptr) {
        return false;
    }
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    }
    ::closedir(dir);
    return true;
}

bool file_size(const std::string& path, std::uint64_t& size) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
    size = static_cast<std::uint64_t>(st.st_size);
    return true;
}

bool remove_file(const std::string& path) {
    return ::unlink(path.c_str()) == 0;
}

bool rename_file(const std::string& from, const std::string& to) {
    return std::rename(from.c_str(), to.c_str()) == 0;
}

bool truncate_file(const std::string& path, std::uint64_t size) {
    return ::truncate(path.c_str(), static_cast<off_t>(size)) == 0;
}

bool read_file(const std::string& path, std::vector<std::uint8_t>& data) {
    File f(path, "rb");
    if (!f) {
        return false;
    }
    data.clear();
    std::uint8_t buf[1024];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f.get())) > 0) {
        data.insert(data.end(), buf, buf + n);
    }
    return std::ferror(f.get()) == 0;
}

bool sync_file(std::FILE* file) {
    if (file == nullptr || std::fflush(file) != 0) {
        return false;
    }
    return ::fsync(::fileno(file)) == 0;
}

bool write_file_durable(const std::string& path, const std::uint8_t* data, std::size_t length) {
    File f(path, "wb");
    if (!f) {
        return false;
    }
    if (length > 0 && std::fwrite(data, 1, length, f.get()) != length) {
        return false;
    }
    return sync_file(f.get()) && f.close();
}

}  // namespace thermolog::fs
