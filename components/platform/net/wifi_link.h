#pragma once
// What the status bar shows for Wi-Fi, as the stock WifiBoard::GetNetworkStateIcon: the hotspot, or the station
// joined with its signal (>= -60 dBm good, >= -70 fair, else weak), or nothing. Set from the Wi-Fi event handlers of
// wifi_net.c and sta_fetch.c (event task), read by the UI task.
#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { WIFI_LINK_OFF = 0, WIFI_LINK_WEAK, WIFI_LINK_FAIR, WIFI_LINK_GOOD, WIFI_LINK_HOTSPOT };

void wifi_link_joined(void);       // the station got an IP: reads the signal of the access point
void wifi_link_lost(void);         // the station left (the hotspot, if on, stays)
void wifi_link_hotspot(int on);
void wifi_link_off(void);          // Wi-Fi stopped
int wifi_link_get(void);

// esp_wifi_start() with panel refreshes held off from just before it until RADIO_SETTLE_MS after: on the device the
// panel line feed underran (stream fault reason=3) 0.39-0.53 s after the radio started, during a refresh. `hold` is
// the platform's refresh gate (set once at boot; without it the radio just starts).
void wifi_link_set_refresh_gate(void (*hold)(bool on));
esp_err_t wifi_link_radio_start(void);

#ifdef __cplusplus
}
#endif
