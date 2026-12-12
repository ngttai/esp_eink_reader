// sd_card.h of the file server, on top of the board storage module.
#include "sd_card.h"

#include "esp_vfs_fat.h"
#include "brookesia/hal_metalio/board/storage.h"

bool sd_card_mount(void)
{
    return esp_metalio_storage_is_mounted();
}

bool sd_card_is_mounted(void)
{
    return esp_metalio_storage_is_mounted();
}

bool sd_card_space(uint64_t *total, uint64_t *free_bytes)
{
    return esp_vfs_fat_info(SD_MOUNT_POINT, total, free_bytes) == ESP_OK;
}
