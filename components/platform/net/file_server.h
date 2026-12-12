#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <stdint.h>

// Web root: the whole card, as the stock file manager. Everything served or written stays below it.
#define FS_ROOT "/sdcard"

bool file_server_start(void);
void file_server_stop(void);
// esp_timer time of the last request or transferred chunk (the start time before any request).
int64_t file_server_last_activity_us(void);
#ifdef __cplusplus
}
#endif
