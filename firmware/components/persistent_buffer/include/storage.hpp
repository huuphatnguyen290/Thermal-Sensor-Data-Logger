#pragma once

#include <cstdint>
#include <string>

#include "esp_err.h"

namespace thermolog::fw {

// Mounts the filesystem that holds the persistent journal. The journal
// itself (shared/storage) only uses POSIX/stdio calls, which ESP-IDF routes
// to FATFS through the VFS layer, so it is the same code as on the host.
struct StorageInfo {
    std::string mount_point;
    std::string journal_root;
    std::uint64_t total_bytes = 0;
    std::uint64_t free_bytes = 0;
    const char* medium = "";
};

esp_err_t mount_journal_storage(StorageInfo& info);

// Refreshes total/free bytes of the mounted volume.
esp_err_t storage_usage(StorageInfo& info);

}  // namespace thermolog::fw
