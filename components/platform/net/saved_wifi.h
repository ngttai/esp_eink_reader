#pragma once
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    char password[65];
} saved_wifi_t;

#define SAVED_WIFI_MAX 11 // /sdcard/wifi.txt plus the ten the vendor-based firmwares keep

// Networks to try: /sdcard/wifi.txt first, then those saved by the stock firmware and its forks (NVS "wifi",
// read only). Returns the count.
size_t saved_wifi_load(saved_wifi_t out[SAVED_WIFI_MAX]);

// Test aid (console "nosaved on|off"): the saved networks still load but match nothing on the air, as when none of
// them is in range. RAM only.
void saved_wifi_hide(bool on);

#ifdef __cplusplus
}
#endif
