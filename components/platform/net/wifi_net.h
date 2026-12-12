#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>

// Starts the SoftAP (Transfer > Hotspot) with `password` (8..63 characters, kept from an earlier start), or a
// new random one when it is empty or not valid; wifi_net_get() tells which.
bool wifi_net_start(const char *password);
void wifi_net_stop(void);
// SSID and password from /sdcard/wifi.txt (one of the saved networks, saved_wifi.c).
bool wifi_net_load_txt(char ssid[33], char pass[65]);

typedef struct {
    char ssid[33];
    char password[65];
    char sta_ip[16];
    int clients;
} wifi_net_status_t;
void wifi_net_get(wifi_net_status_t *out);

// Station only (Transfer > Wi-Fi): no SoftAP, no wifi.txt. The page is served on the joined network.
typedef struct {
    char ssid[33];
    int rssi;
    bool open;
} wifi_net_seen_t;
bool wifi_net_sta_start(void);
// Networks on the air, strongest first, one entry per name. Blocking (a few seconds).
int wifi_net_sta_scan(wifi_net_seen_t *out, int max);
// Join and wait for an IP (15 s at most; *cancel set elsewhere ends it early). 0 on success, else the
// disconnect reason (wifi_err_reason_t), or -1 for a timeout or a cancel.
int wifi_net_sta_join(const char *ssid, const char *password, volatile bool *cancel);
void wifi_net_sta_leave(void);

// True while the hotspot (and its captive portal DNS) is on.
bool wifi_net_hotspot_on(void);

// True if an HTTP Host header names this device (AP IP or current STA IP, any port).
// Used against DNS rebinding.
bool wifi_net_host_allowed(const char *host);
#ifdef __cplusplus
}
#endif
