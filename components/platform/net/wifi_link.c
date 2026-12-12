#include "wifi_link.h"

#include <stdatomic.h>

#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static atomic_int s_sta = WIFI_LINK_OFF;
static atomic_bool s_hotspot;

void wifi_link_joined(void)
{
    wifi_ap_record_t ap = {0};
    int level = WIFI_LINK_GOOD;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        level = ap.rssi >= -60 ? WIFI_LINK_GOOD : ap.rssi >= -70 ? WIFI_LINK_FAIR : WIFI_LINK_WEAK;
    }
    atomic_store(&s_sta, level);
}

void wifi_link_lost(void) { atomic_store(&s_sta, WIFI_LINK_OFF); }

void wifi_link_hotspot(int on) { atomic_store(&s_hotspot, on != 0); }

void wifi_link_off(void)
{
    atomic_store(&s_sta, WIFI_LINK_OFF);
    atomic_store(&s_hotspot, false);
}

int wifi_link_get(void)
{
    return atomic_load(&s_hotspot) ? WIFI_LINK_HOTSPOT : atomic_load(&s_sta);
}

#define RADIO_SETTLE_MS 800

static void (*s_refresh_gate)(bool on);

void wifi_link_set_refresh_gate(void (*hold)(bool on)) { s_refresh_gate = hold; }

esp_err_t wifi_link_radio_start(void)
{
    if (s_refresh_gate == NULL) {
        return esp_wifi_start();
    }
    s_refresh_gate(true); // waits for a refresh in progress
    const esp_err_t e = esp_wifi_start();
    if (e == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(RADIO_SETTLE_MS));
    }
    s_refresh_gate(false);
    return e;
}
