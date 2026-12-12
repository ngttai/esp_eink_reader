/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Storage: the standard fs_fat/sdmmc device `fs_sdcard` keeps its YAML and name (FileSystemIface of
 * brookesia_hal_adaptor finds it), but its init/deinit go through brookesia_hal_metalio storage. The generic
 * dev_fs_fat cannot set the S31 internal-RAM DMA bounce buffer, fails without a card, and cannot hand the card
 * to USB MSC while the adaptor holds a reference.
 */
#include <cstring>
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_private/esp_sys_event_app_init.h"
#include "dev_fs_fat.h"
#include "brookesia/hal_metalio/board/storage.h"

namespace {

constexpr const char *TAG = "metalio_board";

int sdcard_init(void *config, int cfg_size, void **device_handle)
{
    if ((config == nullptr) || (cfg_size != static_cast<int>(sizeof(dev_fs_fat_config_t)))) {
        return ESP_ERR_INVALID_ARG;
    }
    const auto *source = static_cast<const dev_fs_fat_config_t *>(config);
    if ((source->sub_type == nullptr) || (std::strcmp(source->sub_type, "sdmmc") != 0)) {
        ESP_LOGE(TAG, "fs_sdcard: only sub_type sdmmc is supported");
        return ESP_ERR_NOT_SUPPORTED;
    }
    const dev_fs_fat_sdmmc_sub_config_t &sdmmc = source->sub_cfg.sdmmc;
    if (sdmmc.ldo_chan_id != -1) {
        ESP_LOGE(TAG, "fs_sdcard: on-chip LDO power is not supported");
        return ESP_ERR_NOT_SUPPORTED;
    }
    const esp_metalio_storage_config_t parameters = {
        .mount_point = source->mount_point,
        .slot = static_cast<int>(sdmmc.slot),
        .bus_width = static_cast<int>(sdmmc.bus_width),
        .slot_flags = static_cast<uint32_t>(sdmmc.slot_flags),
        .clk = sdmmc.pins.clk,
        .cmd = sdmmc.pins.cmd,
        .d0 = sdmmc.pins.d0,
        .d1 = sdmmc.pins.d1,
        .d2 = sdmmc.pins.d2,
        .d3 = sdmmc.pins.d3,
        .cd = sdmmc.pins.cd,
        .wp = sdmmc.pins.wp,
        .max_freq_khz = static_cast<uint32_t>(source->frequency),
        .format_if_mount_failed = source->vfs_config.format_if_mount_failed,
        .max_files = static_cast<uint32_t>(source->vfs_config.max_files),
        .allocation_unit_size = static_cast<uint32_t>(source->vfs_config.allocation_unit_size),
    };
    return esp_metalio_storage_init(&parameters, device_handle);
}

int sdcard_deinit(void *device_handle)
{
    return esp_metalio_storage_deinit(device_handle);
}

} // namespace

// Replace the ops before app_main, so every user of `fs_sdcard` (adaptor, test app) gets them. Runs after the
// core board_boot handler (900); 910 is used by the light feature.
ESP_PRE_APP_MAIN_HANDLER_REGISTER(metalio_storage_ops, 920)
{
    (void)user_arg;
    (void)ctx;
    const esp_err_t ret = esp_board_device_set_ops(ESP_BOARD_DEVICE_NAME_FS_SDCARD, sdcard_init, sdcard_deinit);
    if (ret != ESP_OK) {
        // Only when no `fs_sdcard` handle exists (YAML block missing): storage is unavailable.
        ESP_LOGE(TAG, "fs_sdcard ops not set, SD card unavailable: %s", esp_err_to_name(ret));
    }
    return ESP_OK; // Never abort the boot for the SD card.
}
