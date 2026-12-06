#include "storage.hpp"

#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdkconfig.h"
#include "sdmmc_cmd.h"

namespace thermolog::fw {

namespace {
constexpr const char* kTag = "storage";
}

esp_err_t mount_journal_storage(StorageInfo& info) {
    esp_vfs_fat_mount_config_t mount = {};
    mount.max_files = 8;
    mount.allocation_unit_size = 16 * 1024;
#if CONFIG_THERMOLOG_STORAGE_SDCARD
    // Never format a card automatically: it may hold unacknowledged data.
    mount.format_if_mount_failed = false;
    info.mount_point = "/sdcard";
    info.medium = "sdcard";

    spi_bus_config_t bus = {};
    bus.mosi_io_num = CONFIG_THERMOLOG_PIN_SD_MOSI;
    bus.miso_io_num = CONFIG_THERMOLOG_PIN_SD_MISO;
    bus.sclk_io_num = CONFIG_THERMOLOG_PIN_SD_SCLK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 4096;
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO), kTag, "sd spi bus");

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = static_cast<gpio_num_t>(CONFIG_THERMOLOG_PIN_SD_CS);
    slot.host_id = SPI3_HOST;
    sdmmc_card_t* card = nullptr;
    ESP_RETURN_ON_ERROR(
        esp_vfs_fat_sdspi_mount(info.mount_point.c_str(), &host, &slot, &mount, &card), kTag,
        "mount sd card");
    sdmmc_card_print_info(stdout, card);
#else
    // The partition is dedicated to the journal; formatting an unreadable
    // one is the only way to make it usable again.
    mount.format_if_mount_failed = true;
    info.mount_point = "/data";
    info.medium = "internal_flash";
    wl_handle_t wl = WL_INVALID_HANDLE;
    ESP_RETURN_ON_ERROR(
        esp_vfs_fat_spiflash_mount_rw_wl(info.mount_point.c_str(), "storage", &mount, &wl), kTag,
        "mount internal storage");
#endif
    info.journal_root = info.mount_point + "/journal";
    storage_usage(info);
    ESP_LOGI(kTag, "%s mounted at %s: %llu of %llu bytes free", info.medium,
             info.mount_point.c_str(), static_cast<unsigned long long>(info.free_bytes),
             static_cast<unsigned long long>(info.total_bytes));
    return ESP_OK;
}

esp_err_t storage_usage(StorageInfo& info) {
    uint64_t total = 0;
    uint64_t free_bytes = 0;
    const esp_err_t err = esp_vfs_fat_info(info.mount_point.c_str(), &total, &free_bytes);
    if (err == ESP_OK) {
        info.total_bytes = total;
        info.free_bytes = free_bytes;
    }
    return err;
}

}  // namespace thermolog::fw
