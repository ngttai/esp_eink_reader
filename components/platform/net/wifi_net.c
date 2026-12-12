// SoftAP bring-up without NVS (Transfer > Hotspot), and station-only mode (Transfer > Wi-Fi).
#include "wifi_net.h"
#include "wifi_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "bootloader_random.h"
#include "soc/soc_caps.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "lwip/sockets.h"
#include "dns_reply.h"
#include "sd_card.h"

static const char *TAG = "wifi";

#define WIFI_TXT_PATH SD_MOUNT_POINT "/wifi.txt"
#define STA_RETRY_MIN_MS 3000
#define STA_RETRY_MAX_MS 60000
#define AP_IP_STR "192.168.4.1"
#define CONFIG_WT_AP_PASSWORD ""
#define CONFIG_WT_AP_CHANNEL 6

static bool s_sta_enabled;
static uint32_t s_retry_ms = STA_RETRY_MIN_MS;
static TimerHandle_t s_retry_timer;
static volatile int s_ap_clients;
static portMUX_TYPE s_ip_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_sta_ip[16];   // "a.b.c.d" while STA has an IP, else ""
static char s_ap_ssid[33];
static char s_ap_pass_shown[65];
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static bool s_wifi_up;
static EventGroupHandle_t s_join_events; // station-only joins: got an IP, or a disconnect (reason below)
static volatile int s_join_reason;
#define JOIN_IP   BIT0
#define JOIN_FAIL BIT1

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
    // Strip a UTF-8 BOM written by Windows Notepad.
    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
        memmove(s, s + 3, strlen(s + 3) + 1);
    }
}

// Copy src into dst[cap]; refuse (instead of silently truncating) if it does not fit.
static bool copy_field(char *dst, size_t cap, const char *src)
{
    const size_t n = strlen(src);
    if (n >= cap) {
        return false;
    }
    memcpy(dst, src, n + 1);
    return true;
}

// wifi.txt: either two lines "SSID\nPASSWORD" or "ssid=..." / "password=..." lines.
bool wifi_net_load_txt(char ssid[33], char pass[65])
{
    FILE *f = fopen(WIFI_TXT_PATH, "r");
    if (!f) {
        return false;
    }
    char line[128];
    int plain = 0;
    bool ok = true;
    ssid[0] = pass[0] = '\0';
    while (ok && fgets(line, sizeof(line), f)) {
        trim(line);
        if (line[0] == '\0' || line[0] == '#') {
            continue;
        }
        if (strncmp(line, "ssid=", 5) == 0) {
            ok = copy_field(ssid, 33, line + 5);
        } else if (strncmp(line, "password=", 9) == 0) {
            ok = copy_field(pass, 65, line + 9);
        } else if (plain == 0) {
            ok = copy_field(ssid, 33, line);
            plain++;
        } else if (plain == 1) {
            ok = copy_field(pass, 65, line);
            plain++;
        }
    }
    fclose(f);
    memset(line, 0, sizeof(line));
    if (!ok) {
        ESP_LOGW(TAG, "%s: SSID > 32 or password > 64 chars, STA disabled", WIFI_TXT_PATH);
        memset(pass, 0, 65);
        return false;
    }
    if (pass[0] && strlen(pass) < 8) {
        ESP_LOGW(TAG, "%s: password shorter than 8 chars, STA disabled", WIFI_TXT_PATH);
        memset(pass, 0, 65);
        return false;
    }
    if (ssid[0] == '\0') {
        ESP_LOGW(TAG, "%s has no SSID, STA disabled", WIFI_TXT_PATH);
        return false;
    }
    return true;
}

static void make_ap_password(char out[65])
{
    const char *fixed = CONFIG_WT_AP_PASSWORD;
    const size_t fixed_len = strlen(fixed);
    if (fixed_len >= 8 && fixed_len <= 63) {
        memcpy(out, fixed, fixed_len + 1);
        return;
    }
    if (fixed_len) {
        ESP_LOGW(TAG, "CONFIG_WT_AP_PASSWORD must be 8..63 chars; using a random one");
    }
    // No 0/O/1/l/I so it is easy to read off the log.
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    const size_t n = sizeof(alphabet) - 1;
    // S31 has an independent TRNG clock that startup already enables, and
    // bootloader_random_disable() would switch it OFF for the whole run. Only
    // chips whose entropy needs RF/SAR get the explicit enable/disable.
#if !SOC_RNG_CLOCK_IS_INDEPENDENT
    bootloader_random_enable();
#endif
    for (int i = 0; i < 10; ++i) {
        out[i] = alphabet[esp_random() % n];
    }
#if !SOC_RNG_CLOCK_IS_INDEPENDENT
    bootloader_random_disable();
#endif
    out[10] = '\0';
}

static void schedule_retry(void)
{
    if (s_retry_timer) {
        xTimerChangePeriod(s_retry_timer, pdMS_TO_TICKS(s_retry_ms), 0);   // also starts it
    }
}

static void retry_cb(TimerHandle_t t)
{
    (void)t;
    // A STA connect scans every channel and stalls the SoftAP; wait while someone uses the AP.
    if (s_ap_clients > 0) {
        schedule_retry();
        return;
    }
    esp_wifi_connect();
}

// ---- captive portal DNS (hotspot only): every name is 192.168.4.1, so a phone's "is there Internet?" check
// reaches the file page and the phone opens it by itself. Not on the Wi-Fi tab (a home network has its own DNS).
static volatile bool s_dns_run;
static SemaphoreHandle_t s_dns_done;

static void dns_task(void *arg)
{
    (void)arg;
    static uint8_t in[512], out[512 + 16];
    static const uint8_t ip[4] = {192, 168, 4, 1};
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "captive DNS: no socket (%d)", errno);
    } else {
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
        const struct timeval wait = {.tv_sec = 0, .tv_usec = 300 * 1000}; // to see a stop
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
        if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            ESP_LOGW(TAG, "captive DNS: bind failed (%d)", errno);
        } else {
            ESP_LOGI(TAG, "captive DNS on port 53");
            while (s_dns_run) {
                struct sockaddr_in from;
                socklen_t from_len = sizeof(from);
                const int n = recvfrom(sock, in, sizeof(in), 0, (struct sockaddr *)&from, &from_len);
                if (n <= 0) {
                    continue;
                }
                const size_t reply = dns_reply(in, (size_t)n, out, sizeof(out), ip);
                if (reply > 0) {
                    sendto(sock, out, reply, 0, (struct sockaddr *)&from, from_len);
                }
            }
        }
        close(sock);
    }
    xSemaphoreGive(s_dns_done);
    vTaskDelete(NULL);
}

static void dns_start(void)
{
    if (s_dns_run) {
        return;
    }
    if (!s_dns_done) {
        s_dns_done = xSemaphoreCreateBinary();
        if (!s_dns_done) {
            return;
        }
    }
    s_dns_run = true;
    if (xTaskCreate(dns_task, "captive_dns", 3072, NULL, 5, NULL) != pdPASS) {
        s_dns_run = false;
        ESP_LOGW(TAG, "captive DNS: no task");
    }
}

static void dns_stop(void)
{
    if (!s_dns_run) {
        return;
    }
    s_dns_run = false;
    if (xSemaphoreTake(s_dns_done, pdMS_TO_TICKS(2000)) != pdTRUE) { // the task wakes every 300 ms
        ESP_LOGW(TAG, "captive DNS: stop timed out");
    }
}

bool wifi_net_hotspot_on(void) { return s_dns_run; }

bool wifi_net_host_allowed(const char *host)
{
    if (!host) {
        return false;
    }
    const char *colon = strchr(host, ':');
    const size_t n = colon ? (size_t)(colon - host) : strlen(host);
    if (n == strlen(AP_IP_STR) && strncmp(host, AP_IP_STR, n) == 0) {
        return true;
    }
    bool ok = false;
    taskENTER_CRITICAL(&s_ip_lock);
    ok = s_sta_ip[0] && n == strlen(s_sta_ip) && strncmp(host, s_sta_ip, n) == 0;
    taskEXIT_CRITICAL(&s_ip_lock);
    return ok;
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_AP_STACONNECTED: {
            const wifi_event_ap_staconnected_t *e = data;
            s_ap_clients++;
            ESP_LOGI(TAG, "AP: client " MACSTR " joined", MAC2STR(e->mac));
            break;
        }
        case WIFI_EVENT_AP_STADISCONNECTED: {
            const wifi_event_ap_stadisconnected_t *e = data;
            if (s_ap_clients > 0) s_ap_clients--;
            ESP_LOGI(TAG, "AP: client " MACSTR " left (reason %d)", MAC2STR(e->mac), e->reason);
            break;
        }
        case WIFI_EVENT_STA_START:
            if (s_sta_enabled) {
                esp_wifi_connect();
            }
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *e = data;
            if (s_join_events) {
                s_join_reason = e->reason;
                xEventGroupSetBits(s_join_events, JOIN_FAIL);
            }
            wifi_link_lost();
            if (!s_sta_enabled) {
                break;
            }
            taskENTER_CRITICAL(&s_ip_lock);
            s_sta_ip[0] = '\0';
            taskEXIT_CRITICAL(&s_ip_lock);
            // Never call esp_wifi_connect() in a tight loop; back off up to 60 s, never give up.
            ESP_LOGW(TAG, "STA disconnected (reason %d), retry in %u s", e->reason, (unsigned)(s_retry_ms / 1000));
            schedule_retry();
            s_retry_ms = s_retry_ms * 2 > STA_RETRY_MAX_MS ? STA_RETRY_MAX_MS : s_retry_ms * 2;
            break;
        }
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        s_retry_ms = STA_RETRY_MIN_MS;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&e->ip_info.ip));
        taskENTER_CRITICAL(&s_ip_lock);
        memcpy(s_sta_ip, ip, sizeof(s_sta_ip));
        taskEXIT_CRITICAL(&s_ip_lock);
        wifi_link_joined();
        if (s_join_events) {
            xEventGroupSetBits(s_join_events, JOIN_IP);
        }
        ESP_LOGI(TAG, "STA got IP " IPSTR " -> open http://" IPSTR "/", IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.ip));
    } else if (base == IP_EVENT && id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        const ip_event_assigned_ip_to_client_t *e = data;
        ESP_LOGI(TAG, "AP: gave " IPSTR " to a client", IP2STR(&e->ip));
    }
}

#define CHECK(x) do { esp_err_t _e = (x); if (_e != ESP_OK) { \
    ESP_LOGE(TAG, "%s failed: %s", #x, esp_err_to_name(_e)); return false; } } while (0)

static bool ap_start(const char *password)
{
    char ap_pass[65];
    const size_t kept_len = password ? strlen(password) : 0;
    if (kept_len >= 8 && kept_len <= 63) { // WPA2 limits; the kept one from an earlier start
        memcpy(ap_pass, password, kept_len + 1);
    } else {
        make_ap_password(ap_pass);   // before esp_wifi_init(): see bootloader_random_enable()
    }
    CHECK(esp_netif_init());
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(e));
        return false;
    }
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) {
        ESP_LOGE(TAG, "AP netif create failed");
        return false;
    }

    // Access point only: joining a network is the Wi-Fi tab's job (wifi.txt no longer joins here).
    s_sta_enabled = false;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;
    CHECK(esp_wifi_init(&cfg));
    CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = {0};
    const int ssid_len = snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "esp_reader-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = (uint8_t)ssid_len;
    memcpy(ap.ap.password, ap_pass, strlen(ap_pass));   // <= 63 chars, struct is zeroed
    ap.ap.channel = CONFIG_WT_AP_CHANNEL;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;

    CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    CHECK(wifi_link_radio_start());
    // Max throughput while transferring; the real firmware should restore PS afterwards.
    esp_wifi_set_ps(WIFI_PS_NONE);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s", (const char *)ap.ap.ssid);
    snprintf(s_ap_pass_shown, sizeof(s_ap_pass_shown), "%s", ap_pass);
    s_wifi_up = true;
    wifi_link_hotspot(1);
    dns_start();

    ESP_LOGI(TAG, "SoftAP SSID=%s -> http://" AP_IP_STR "/ (password on screen)", (char *)ap.ap.ssid);
    return true;
}

static bool sta_start(void)
{
    CHECK(esp_netif_init());
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(e));
        return false;
    }
    if (!s_join_events) {
        s_join_events = xEventGroupCreate();
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_sta_netif || !s_join_events) {
        ESP_LOGE(TAG, "STA netif create failed");
        return false;
    }
    if (s_retry_timer == NULL) {
        s_retry_timer = xTimerCreate("sta_retry", pdMS_TO_TICKS(STA_RETRY_MIN_MS), pdFALSE, NULL, retry_cb);
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;
    CHECK(esp_wifi_init(&cfg));
    CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    CHECK(wifi_link_radio_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
    s_ap_ssid[0] = s_ap_pass_shown[0] = '\0';
    s_wifi_up = true;
    ESP_LOGI(TAG, "station only (Wi-Fi transfer over a network)");
    return true;
}

// A start that fails half way undoes what it did (netif, timer, handlers, driver): left behind, they held internal
// RAM and the next start failed on the netif key already in use.
bool wifi_net_start(const char *password)
{
    if (ap_start(password)) {
        return true;
    }
    wifi_net_stop();
    return false;
}

bool wifi_net_sta_start(void)
{
    if (sta_start()) {
        return true;
    }
    wifi_net_stop();
    return false;
}

int wifi_net_sta_scan(wifi_net_seen_t *out, int max)
{
    // Longer than the driver default (0..120 ms a channel): on the device a first scan right after the radio
    // started missed the saved network.
    wifi_scan_config_t scan = {0};
    scan.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan.scan_time.active.min = 100;
    scan.scan_time.active.max = 300;
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) {
        return 0;
    }
    uint16_t found = 30;
    wifi_ap_record_t *records = calloc(found, sizeof(*records));
    if (records == NULL) {
        esp_wifi_clear_ap_list();
        return 0;
    }
    int count = 0;
    if (esp_wifi_scan_get_ap_records(&found, records) == ESP_OK) {
        for (uint16_t r = 0; r < found && count < max; ++r) { // the driver sorts by signal
            const char *ssid = (const char *)records[r].ssid;
            bool seen = ssid[0] == '\0';
            for (int i = 0; i < count && !seen; ++i) {
                seen = strcmp(out[i].ssid, ssid) == 0;
            }
            if (!seen) {
                strlcpy(out[count].ssid, ssid, sizeof(out[count].ssid));
                out[count].rssi = records[r].rssi;
                out[count].open = records[r].authmode == WIFI_AUTH_OPEN;
                ++count;
            }
        }
    }
    free(records);
    return count;
}

int wifi_net_sta_join(const char *ssid, const char *password, volatile bool *cancel)
{
    wifi_net_sta_leave();
    vTaskDelay(pdMS_TO_TICKS(150)); // the disconnect event of the network left must not count for this join
    wifi_config_t sta = {0};
    const size_t ssid_len = strlen(ssid), pass_len = strlen(password);
    if (ssid_len == 0 || ssid_len > 32 || pass_len > 64) {
        return -1;
    }
    memcpy(sta.sta.ssid, ssid, ssid_len);
    memcpy(sta.sta.password, password, pass_len);
    sta.sta.threshold.authmode = pass_len ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.pmf_cfg.capable = true;
    sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta.sta.failure_retry_cnt = 1; // as the stock: one retry inside the driver, then the reason
    xEventGroupClearBits(s_join_events, JOIN_IP | JOIN_FAIL);
    s_join_reason = 0;
    int result = -1;
    if (esp_wifi_set_config(WIFI_IF_STA, &sta) == ESP_OK && esp_wifi_connect() == ESP_OK) {
        for (int waited = 0; waited < 15000 && !(cancel && *cancel); waited += 200) {
            const EventBits_t bits = xEventGroupWaitBits(s_join_events, JOIN_IP | JOIN_FAIL, pdFALSE, pdFALSE,
                                     pdMS_TO_TICKS(200));
            if (bits & JOIN_IP) {
                result = 0;
                break;
            }
            if (bits & JOIN_FAIL) {
                result = s_join_reason ? s_join_reason : -1;
                break;
            }
        }
    }
    memset(&sta, 0, sizeof(sta));
    if (result == 0) {
        s_retry_ms = STA_RETRY_MIN_MS;
        s_sta_enabled = true; // from now on a dropped link is joined again (backing off)
    } else {
        esp_wifi_disconnect();
        ESP_LOGW(TAG, "join \"%s\" failed: %d", ssid, result);
    }
    return result;
}

void wifi_net_sta_leave(void)
{
    s_sta_enabled = false;
    if (s_retry_timer) {
        xTimerStop(s_retry_timer, portMAX_DELAY);
    }
    esp_wifi_disconnect();
    taskENTER_CRITICAL(&s_ip_lock);
    s_sta_ip[0] = '\0';
    taskEXIT_CRITICAL(&s_ip_lock);
}

// Safe after a partly failed start: every step tolerates "not initialized".
void wifi_net_stop(void)
{
    dns_stop();
    s_wifi_up = false;
    s_sta_enabled = false;
    if (s_retry_timer) {
        xTimerDelete(s_retry_timer, portMAX_DELAY);
        s_retry_timer = NULL;
    }
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event);
    esp_event_handler_unregister(IP_EVENT, ESP_EVENT_ANY_ID, on_wifi_event);
    esp_wifi_stop();
    esp_wifi_deinit();
    wifi_link_off();
    if (s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
    if (s_sta_netif) {
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = NULL;
    }
    s_ap_clients = 0;
    s_retry_ms = STA_RETRY_MIN_MS;
    taskENTER_CRITICAL(&s_ip_lock);
    s_sta_ip[0] = '\0';
    taskEXIT_CRITICAL(&s_ip_lock);
    // Where internal RAM goes over a day of Wi-Fi use (the web server needs about 86 KB with the hotspot).
    ESP_LOGI(TAG, "stopped: internal free %u, largest %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

void wifi_net_get(wifi_net_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_wifi_up) {
        return;
    }
    snprintf(out->ssid, sizeof(out->ssid), "%s", s_ap_ssid);
    snprintf(out->password, sizeof(out->password), "%s", s_ap_pass_shown);
    taskENTER_CRITICAL(&s_ip_lock);
    memcpy(out->sta_ip, s_sta_ip, sizeof(out->sta_ip));
    taskEXIT_CRITICAL(&s_ip_lock);
    out->clients = s_ap_clients;
}
