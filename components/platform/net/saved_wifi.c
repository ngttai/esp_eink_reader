// Record format of components/esp-wifi-connect/ssid_manager.cc (MIT): blob "config" = pending flag byte followed by
// {"version":1,"networks":[{"ssid":..,"password":..}]}; older firmwares used ssid[N] / password[N] strings.
#include "saved_wifi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "nvs.h"
#include "wifi_net.h"

static size_t add(saved_wifi_t *out, size_t count, const char *ssid, const char *password)
{
    if (count >= SAVED_WIFI_MAX || ssid[0] == '\0' || strlen(ssid) > 32 || strlen(password) > 64) {
        return count;
    }
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(out[i].ssid, ssid) == 0) {
            return count;
        }
    }
    strlcpy(out[count].ssid, ssid, sizeof(out[count].ssid));
    strlcpy(out[count].password, password, sizeof(out[count].password));
    return count + 1;
}

// Saved on this firmware's Wi-Fi screen: lines of "ssid\tpassword".
static size_t from_own(saved_wifi_t *out, size_t count)
{
    nvs_handle_t nvs;
    if (nvs_open("esp_reader", NVS_READONLY, &nvs) != ESP_OK) {
        return count;
    }
    size_t size = 0;
    char *text = NULL;
    if (nvs_get_str(nvs, "wifi_list", NULL, &size) == ESP_OK && size > 1 && size < 1024) {
        text = calloc(1, size);
        if (text != NULL && nvs_get_str(nvs, "wifi_list", text, &size) == ESP_OK) {
            char *rest = text, *line = NULL;
            while ((line = strsep(&rest, "\n")) != NULL) {
                char *tab = strchr(line, '\t');
                if (tab != NULL) {
                    *tab = '\0';
                    count = add(out, count, line, tab + 1);
                }
            }
        }
    }
    if (text != NULL) {
        memset(text, 0, size);
        free(text);
    }
    nvs_close(nvs);
    return count;
}

static size_t from_record(nvs_handle_t nvs, saved_wifi_t *out, size_t count, bool *found)
{
    size_t size = 0;
    if (nvs_get_blob(nvs, "config", NULL, &size) != ESP_OK || size < 2 || size > 8193) {
        return count;
    }
    char *record = calloc(1, size + 1);
    if (record == NULL) {
        return count;
    }
    if (nvs_get_blob(nvs, "config", record, &size) == ESP_OK) {
        *found = true;
        cJSON *root = cJSON_Parse(record + 1);
        const cJSON *entry = NULL;
        cJSON_ArrayForEach(entry, cJSON_GetObjectItemCaseSensitive(root, "networks")) {
            const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(entry, "ssid");
            const cJSON *password = cJSON_GetObjectItemCaseSensitive(entry, "password");
            if (cJSON_IsString(ssid) && cJSON_IsString(password)) {
                count = add(out, count, ssid->valuestring, password->valuestring);
            }
        }
        cJSON_Delete(root);
    }
    memset(record, 0, size);
    free(record);
    return count;
}

static size_t load_all(saved_wifi_t out[SAVED_WIFI_MAX])
{
    size_t count = 0;
    char ssid[33] = "", password[65] = "";
    if (wifi_net_load_txt(ssid, password)) {
        count = add(out, count, ssid, password);
    }
    count = from_own(out, count);
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) {
        return count;
    }
    bool record = false;
    count = from_record(nvs, out, count, &record);
    for (int i = 0; !record && i < 10; ++i) {
        char key[16];
        size_t ssid_len = sizeof(ssid), password_len = sizeof(password);
        snprintf(key, sizeof(key), i ? "ssid%d" : "ssid", i);
        if (nvs_get_str(nvs, key, ssid, &ssid_len) != ESP_OK) {
            continue;
        }
        snprintf(key, sizeof(key), i ? "password%d" : "password", i);
        if (nvs_get_str(nvs, key, password, &password_len) == ESP_OK) {
            count = add(out, count, ssid, password);
        }
    }
    nvs_close(nvs);
    memset(password, 0, sizeof(password));
    return count;
}

static bool s_hidden; // console "nosaved": RAM only, off after a restart

void saved_wifi_hide(bool on) { s_hidden = on; }

size_t saved_wifi_load(saved_wifi_t out[SAVED_WIFI_MAX])
{
    const size_t count = load_all(out);
    for (size_t i = 0; s_hidden && i < count; ++i) {
        out[i].ssid[0] = '\x01'; // matches no network on the air
    }
    return count;
}
