// A short station-mode session for the weather request. Credentials come from /sdcard/wifi.txt only.
#include "wifi_link.h"
#include "sta_fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "saved_wifi.h"

static const char *TAG = "sta";
#define BIT_IP   BIT0
#define BIT_FAIL BIT1

static EventGroupHandle_t s_events;

// The first saved network that is on the air.
static const saved_wifi_t *pick(const saved_wifi_t *list, size_t count)
{
    if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
        return NULL;
    }
    uint16_t found = 20;
    wifi_ap_record_t *records = calloc(found, sizeof(*records));
    if (records == NULL) {
        esp_wifi_clear_ap_list();
        return NULL;
    }
    const saved_wifi_t *chosen = NULL;
    if (esp_wifi_scan_get_ap_records(&found, records) == ESP_OK) {
        for (size_t i = 0; chosen == NULL && i < count; ++i) {
            for (uint16_t r = 0; r < found; ++r) {
                if (strcmp((const char *)records[r].ssid, list[i].ssid) == 0) {
                    chosen = &list[i];
                    break;
                }
            }
        }
    }
    free(records);
    return chosen;
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_link_lost();
        xEventGroupSetBits(s_events, BIT_FAIL);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        wifi_link_joined();
        xEventGroupSetBits(s_events, BIT_IP);
    }
}

bool sta_session(void (*work)(void *ctx), void *ctx)
{
    saved_wifi_t *list = calloc(SAVED_WIFI_MAX, sizeof(*list));
    if (list == NULL) {
        return false;
    }
    const size_t count = saved_wifi_load(list);
    bool ok = false;
    if (s_events == NULL) {
        s_events = xEventGroupCreate();
    }
    xEventGroupClearBits(s_events, BIT_IP | BIT_FAIL);
    const esp_err_t init = esp_netif_init();
    const esp_err_t loop = esp_event_loop_create_default();
    esp_netif_t *netif = NULL;
    if (count > 0 && init == ESP_OK && (loop == ESP_OK || loop == ESP_ERR_INVALID_STATE)) {
        netif = esp_netif_create_default_wifi_sta();
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;
    if (netif != NULL && esp_wifi_init(&cfg) == ESP_OK) {
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
        if (esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK && wifi_link_radio_start() == ESP_OK) {
            const saved_wifi_t *network = pick(list, count);
            wifi_config_t sta = {0};
            if (network != NULL) {
                memcpy(sta.sta.ssid, network->ssid, strlen(network->ssid));
                memcpy(sta.sta.password, network->password, strlen(network->password));
                sta.sta.threshold.authmode = network->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
            }
            if (network != NULL && esp_wifi_set_config(WIFI_IF_STA, &sta) == ESP_OK && esp_wifi_connect() == ESP_OK) {
                const EventBits_t bits = xEventGroupWaitBits(s_events, BIT_IP | BIT_FAIL, pdFALSE, pdFALSE,
                                         pdMS_TO_TICKS(15000));
                if (bits & BIT_IP) {
                    work(ctx);
                    ok = true;
                }
            }
            if (!ok) {
                ESP_LOGW(TAG, "no saved network could be joined (%u saved)", (unsigned)count);
            }
            memset(&sta, 0, sizeof(sta));
        }
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event);
        esp_wifi_stop();
        esp_wifi_deinit();
        wifi_link_off();
    }
    if (netif != NULL) {
        esp_netif_destroy_default_wifi(netif);
    }
    memset(list, 0, SAVED_WIFI_MAX * sizeof(*list));
    free(list);
    ESP_LOGI(TAG, "Wi-Fi off: internal free %u, largest %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ok;
}

size_t sta_scan(char names[][33], bool open[], size_t max)
{
    size_t count = 0;
    const esp_err_t init = esp_netif_init();
    const esp_err_t loop = esp_event_loop_create_default();
    if (init != ESP_OK || (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE)) {
        return 0;
    }
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;
    if (netif != NULL && esp_wifi_init(&cfg) == ESP_OK) {
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        uint16_t found = 30;
        wifi_ap_record_t *records = calloc(found, sizeof(*records));
        if (records != NULL && esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK && wifi_link_radio_start() == ESP_OK &&
                esp_wifi_scan_start(NULL, true) == ESP_OK &&
                esp_wifi_scan_get_ap_records(&found, records) == ESP_OK) {
            for (uint16_t r = 0; r < found && count < max; ++r) {
                const char *ssid = (const char *)records[r].ssid;
                bool seen = ssid[0] == '\0';
                for (size_t i = 0; i < count && !seen; ++i) {
                    seen = strcmp(names[i], ssid) == 0;
                }
                if (!seen) {
                    open[count] = records[r].authmode == WIFI_AUTH_OPEN;
                    strlcpy(names[count++], ssid, 33);
                }
            }
        }
        free(records);
        esp_wifi_stop();
        esp_wifi_deinit();
    }
    if (netif != NULL) {
        esp_netif_destroy_default_wifi(netif);
    }
    return count;
}

bool sta_get(const char *url, char *buf, size_t size)
{
    const esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 8000,
        .user_agent = "eink-reader",
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        return false;
    }
    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int n = esp_http_client_read_response(client, buf, (int)size - 1);
        if (n > 0 && esp_http_client_get_status_code(client) == 200) {
            buf[n] = '\0';
            ok = true;
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return ok;
}
