// Transfer > Wi-Fi: the web file page served on a Wi-Fi network the device joins (the stock "Wi-Fi" transfer mode,
// network_wifi.cc). One task owns a session: radio on in station mode, scan, join the first saved network on the
// air (most recent first; a failure tries the next), then the file server. The UI asks for a join or a new list;
// a stop ends the session and turns the radio off. Passwords are never logged.
#include "platform/platform.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "brookesia/hal_metalio/board/storage.h"
#include "file_server.h"
#include "saved_wifi.h"
#include "diag.hpp"
#include "radio.hpp"
#include "wifi_net.h"

namespace {

const char *TAG = "wifi_send";
constexpr int MAX_SEEN = 20;

enum class Cmd { None, Join, List, Stop };

SemaphoreHandle_t s_mux;
TaskHandle_t s_task;
plat::SendInfo s_info; // guarded by s_mux
Cmd s_cmd = Cmd::None; // guarded by s_mux
std::string s_cmd_ssid, s_cmd_password;
volatile bool s_cancel; // ends a join in progress (a stop, or a newer request)
bool s_server_on;
bool s_claimed;

void set_state(plat::SendState state, const std::string &ssid = std::string())
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.state = state;
    s_info.ssid = ssid;
    if (state != plat::SendState::Ready) {
        s_info.url.clear();
    }
    xSemaphoreGive(s_mux);
}

void set_error(plat::SendError error, const std::string &ssid)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.error = error;
    s_info.error_ssid = ssid;
    xSemaphoreGive(s_mux);
}

// The saved networks with their passwords, this firmware's most recent first (saved_wifi_load order).
size_t load_saved(saved_wifi_t *list)
{
    return saved_wifi_load(list);
}

// Scan and publish the list: saved networks on the air first, in saved order, then the others by signal.
void scan(const saved_wifi_t *saved, size_t saved_count)
{
    set_state(plat::SendState::Scanning);
    wifi_net_seen_t *seen = static_cast<wifi_net_seen_t *>(calloc(MAX_SEEN, sizeof(wifi_net_seen_t)));
    const int count = seen != nullptr ? wifi_net_sta_scan(seen, MAX_SEEN) : 0;
    std::vector<plat::SendNet> nets;
    for (size_t s = 0; s < saved_count; ++s) {
        for (int i = 0; i < count; ++i) {
            if (std::strcmp(seen[i].ssid, saved[s].ssid) == 0) {
                nets.push_back({seen[i].ssid, true, seen[i].open});
            }
        }
    }
    for (int i = 0; i < count; ++i) {
        bool saved_one = false;
        for (size_t s = 0; s < saved_count && !saved_one; ++s) {
            saved_one = std::strcmp(seen[i].ssid, saved[s].ssid) == 0;
        }
        if (!saved_one) {
            nets.push_back({seen[i].ssid, false, seen[i].open});
        }
    }
    free(seen);
    ESP_LOGI(TAG, "scan: %d networks, %u saved", count, (unsigned)saved_count);
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.nets = std::move(nets);
    xSemaphoreGive(s_mux);
}

bool any_saved()
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    bool found = false;
    for (const auto &n : s_info.nets) {
        found = found || n.saved;
    }
    xSemaphoreGive(s_mux);
    return found;
}

plat::SendError error_of(int reason)
{
    switch (reason) { // the stock Network_DisconnectReasonText() groups
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_LEAVE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
    case WIFI_REASON_IE_IN_4WAY_DIFFERS:
    case WIFI_REASON_802_1X_AUTH_FAILED:
        return plat::SendError::WrongPassword;
    case WIFI_REASON_NO_AP_FOUND:
        return plat::SendError::NotFound;
    default:
        return plat::SendError::NoJoin;
    }
}

void server_off()
{
    if (s_server_on) {
        file_server_stop();
        s_server_on = false;
    }
}

// Join one network; on success start the file server, save the network on top of the list, and go Ready.
bool join(const std::string &ssid, const std::string &password)
{
    server_off();
    set_state(plat::SendState::Joining, ssid);
    set_error(plat::SendError::None, std::string());
    ESP_LOGI(TAG, "joining \"%s\"", ssid.c_str());
    const int result = wifi_net_sta_join(ssid.c_str(), password.c_str(), &s_cancel);
    if (s_cancel) {
        return false;
    }
    if (result != 0) {
        set_error(result < 0 ? plat::SendError::NoJoin : error_of(result), ssid);
        return false;
    }
    if (!file_server_start()) {
        wifi_net_sta_leave();
        set_error(plat::SendError::NoServer, ssid);
        return false;
    }
    s_server_on = true;
    plat::wifi_save(ssid, password); // most recent first; the password is not asked again
    wifi_net_status_t status;
    wifi_net_get(&status);
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.state = plat::SendState::Ready;
    s_info.ssid = ssid;
    s_info.url = std::string("http://") + status.sta_ip + "/";
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "ready on \"%s\": http://%s/", ssid.c_str(), status.sta_ip);
    return true;
}

// The saved networks seen in the last scan, in order, until one works.
void join_saved(const saved_wifi_t *saved, size_t saved_count)
{
    std::vector<std::string> candidates;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    for (const auto &n : s_info.nets) {
        if (n.saved) {
            candidates.push_back(n.ssid);
        }
    }
    xSemaphoreGive(s_mux);
    plat::SendError first_error = plat::SendError::None;
    std::string first_ssid;
    for (const auto &ssid : candidates) {
        if (s_cancel) {
            return;
        }
        for (size_t s = 0; s < saved_count; ++s) {
            if (ssid == saved[s].ssid) {
                if (join(ssid, saved[s].password)) {
                    return;
                }
                if (first_error == plat::SendError::None) {
                    xSemaphoreTake(s_mux, portMAX_DELAY);
                    first_error = s_info.error;
                    first_ssid = s_info.error_ssid;
                    xSemaphoreGive(s_mux);
                }
                break;
            }
        }
    }
    // Report the first failure (the most recent network): a changed password is the likely one to fix.
    set_error(first_error, first_ssid);
    set_state(plat::SendState::Listed);
}

void session(void *)
{
    // A weather / clock request, or the hotspot / Ask AI still stopping, may hold the radio for a while: wait.
    bool taken = false;
    for (int i = 0; !(taken = plat::radio_take(plat::RadioUser::Send)) && i < 300 && !s_cancel; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (taken) {
        plat::diag_mark("transfer");
    }
    saved_wifi_t *saved = static_cast<saved_wifi_t *>(calloc(SAVED_WIFI_MAX, sizeof(saved_wifi_t)));
    size_t saved_count = 0;
    bool up = false;
    if (taken && !s_cancel && saved != nullptr) {
        s_claimed = esp_metalio_storage_claim(ESP_METALIO_STORAGE_OWNER_WIFI) == ESP_OK;
        up = s_claimed && wifi_net_sta_start();
    }
    if (!up) {
        set_error(plat::SendError::NoRadio, std::string());
        set_state(plat::SendState::Listed);
    } else {
        saved_count = load_saved(saved);
        scan(saved, saved_count);
        // A saved network missing from the scan may just have been missed: look twice more before listing.
        for (int again = 0; again < 2 && saved_count > 0 && !any_saved() && !s_cancel; ++again) {
            ESP_LOGI(TAG, "no saved network seen, scanning again");
            scan(saved, saved_count);
        }
        join_saved(saved, saved_count);
    }
    for (;;) {
        Cmd cmd = Cmd::None;
        std::string ssid, password;
        while (cmd == Cmd::None) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            cmd = s_cmd;
            s_cmd = Cmd::None;
            ssid.swap(s_cmd_ssid);
            password.swap(s_cmd_password);
            // Cleared with the command taken: a request posted from here on cancels the work below.
            s_cancel = false;
            xSemaphoreGive(s_mux);
        }
        if (cmd == Cmd::Stop) {
            break;
        }
        if (!up) {
            set_state(plat::SendState::Listed); // NoRadio stays shown
            continue;
        }
        saved_count = load_saved(saved);
        if (cmd == Cmd::List) {
            server_off();
            wifi_net_sta_leave();
            set_error(plat::SendError::None, std::string());
            scan(saved, saved_count);
            set_state(plat::SendState::Listed);
        } else {
            if (password.empty()) {
                for (size_t s = 0; s < saved_count; ++s) {
                    if (ssid == saved[s].ssid) {
                        password = saved[s].password;
                        break;
                    }
                }
            }
            if (!join(ssid, password) && !s_cancel) {
                set_state(plat::SendState::Listed);
            }
        }
        std::fill(password.begin(), password.end(), '\0');
    }
    server_off();
    wifi_net_stop();
    if (s_claimed) {
        (void)esp_metalio_storage_release(ESP_METALIO_STORAGE_OWNER_WIFI);
        s_claimed = false;
    }
    if (saved != nullptr) {
        std::memset(saved, 0, SAVED_WIFI_MAX * sizeof(saved_wifi_t));
        free(saved);
    }
    if (taken) {
        plat::radio_give(plat::RadioUser::Send);
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info = plat::SendInfo();
    s_task = nullptr;
    xSemaphoreGive(s_mux);
    ESP_LOGI(TAG, "Wi-Fi transfer off");
    if (taken) {
        plat::diag_check("transfer"); // marked from this task too: its stack counts in both
    }
    vTaskDelete(nullptr);
}

void post(Cmd cmd, const std::string &ssid = std::string(), const std::string &password = std::string())
{
    if (s_mux == nullptr) { // never started
        return;
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_task == nullptr) {
        xSemaphoreGive(s_mux);
        return;
    }
    s_cmd = cmd;
    s_cmd_ssid = ssid;
    s_cmd_password = password;
    s_cancel = true; // a join in progress gives way to the newer request
    xTaskNotifyGive(s_task);
    xSemaphoreGive(s_mux);
}

} // namespace

namespace plat {

bool wifi_send_start()
{
    if (s_mux == nullptr) {
        s_mux = xSemaphoreCreateMutex();
    }
    if (s_mux == nullptr || s_task != nullptr) {
        return false;
    }
    s_info = SendInfo();
    s_info.state = SendState::Starting;
    s_cmd = Cmd::None;
    s_cancel = false;
    if (xTaskCreate(session, "wifi_send", 6144, nullptr, 4, &s_task) != pdPASS) {
        s_task = nullptr;
        s_info = SendInfo();
        return false;
    }
    return true;
}

void wifi_send_join(const std::string &ssid, const std::string &password) { post(Cmd::Join, ssid, password); }

void wifi_send_list() { post(Cmd::List); }

SendInfo wifi_send_poll()
{
    if (s_mux == nullptr) {
        return SendInfo();
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    SendInfo info = s_info;
    xSemaphoreGive(s_mux);
    if (info.state == SendState::Ready) {
        info.unused_s = static_cast<uint32_t>((esp_timer_get_time() - file_server_last_activity_us()) / 1000000);
        // The driver joins again by itself when the link drops, maybe with a new address: show the one now,
        // and "connecting" while there is none.
        wifi_net_status_t status;
        wifi_net_get(&status);
        if (status.sta_ip[0] == '\0') {
            info.state = SendState::Joining;
            info.url.clear();
        } else {
            info.url = std::string("http://") + status.sta_ip + "/";
        }
    }
    return info;
}

void wifi_send_stop()
{
    post(Cmd::Stop);
    // A join gives way within 200 ms and the radio stops fast; 20 s covers a whole join (15 s) all the same.
    for (int i = 0; i < 400 && s_task != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_task != nullptr) {
        ESP_LOGW(TAG, "stop: the session still runs; it frees the radio when it ends");
    }
}

} // namespace plat
