#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SD_MOUNT_POINT "/sdcard"

bool sd_card_mount(void);
bool sd_card_is_mounted(void);
bool sd_card_space(uint64_t *total, uint64_t *free_bytes);
