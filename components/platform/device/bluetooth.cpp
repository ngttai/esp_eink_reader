// Bluetooth page commands on the BH1098G chip (HAL board/audio.h). One worker task runs one command at a time; the
// UI task posts commands and reads a copy of the state. The chip mode itself is tracked by the HAL.
#include "platform/platform.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "brookesia/hal_metalio/board/audio.h"

namespace {

const char *TAG = "bt_page";
constexpr uint32_t MODE_TIMEOUT_MS = 5000;
constexpr uint32_t SCAN_TIMEOUT_MS = 20000;    // the chip inquires for ~10 s, then "INQ COMPLETE"
constexpr uint32_t CONNECT_TIMEOUT_MS = 15000;

SemaphoreHandle_t s_mux;
TaskHandle_t s_task;
plat::BtInfo s_info;            // guarded by s_mux
plat::BtAction s_next = plat::BtAction::None; // posted, not started (guarded by s_mux)
plat::BtMode s_next_mode = plat::BtMode::Unknown;
std::string s_next_addr;
volatile uint32_t s_reconnect_ms; // the last "RECONNECT ..." line: the chip joins its last device by itself
volatile uint32_t s_heard_ms;     // the last line of any kind

void on_chip_line(const char *line, void *)
{
    s_heard_ms = plat::millis();
    if (std::strstr(line, "RECONNECT") != nullptr) {
        s_reconnect_ms = plat::millis();
    }
}

// After a restart in mode 2: the chip reconnects its last device by itself ("RECONNECT DEVICE NAME:..." every few
// seconds), and an AT+CONNECT sent meanwhile times out. Wait while it tries; connect only when it
// does not (no RECONNECT line for 10 s), or after 30 s.
esp_err_t reconnect(const std::string &addr)
{
    const uint32_t start = plat::millis();
    while (plat::millis() - start < 30000) {
        if (esp_metalio_bt_audio_is_connected()) {
            return ESP_OK;
        }
        const uint32_t now = plat::millis();
        if (now - start > 3000 && now - s_reconnect_ms > 10000) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return esp_metalio_bt_audio_is_connected() ? ESP_OK : esp_metalio_bt_audio_connect(addr.c_str(), CONNECT_TIMEOUT_MS);
}

plat::BtError error_of(esp_err_t err)
{
    switch (err) {
    case ESP_OK:
        return plat::BtError::None;
    case ESP_ERR_TIMEOUT:
        return plat::BtError::NoReply;
    case ESP_ERR_NOT_SUPPORTED:
        return plat::BtError::NotSupported;
    case ESP_ERR_INVALID_STATE:
        return plat::BtError::NotReady;
    default:
        return plat::BtError::Failed;
    }
}

void set_connected(const std::string &addr)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.connected_addr = addr;
    xSemaphoreGive(s_mux);
}

void finish(plat::BtError error, const char *version = nullptr, const char *name = nullptr)
{
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_info.busy = false;
    s_info.error = error;
    s_info.mode = static_cast<plat::BtMode>(esp_metalio_bt_audio_get_mode());
    if (version != nullptr) {
        s_info.version = version;
    }
    if (name != nullptr) {
        s_info.name = name;
    }
    ++s_info.changes;
    xSemaphoreGive(s_mux);
}

void worker(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_mux, portMAX_DELAY);
        const plat::BtAction action = s_next;
        const plat::BtMode mode = s_next_mode;
        const std::string addr = s_next_addr;
        s_next = plat::BtAction::None;
        xSemaphoreGive(s_mux);
        if (!esp_metalio_bt_audio_is_ready()) {
            finish(plat::BtError::NotReady);
            continue;
        }
        switch (action) {
        case plat::BtAction::Info: {
            char version[32] = "", reply[96] = "";
            const esp_err_t v = esp_metalio_bt_audio_query_version(version, sizeof(version), 2000);
            const esp_err_t n = esp_metalio_bt_audio_exchange("AT+GLBN=1", "AT+LOCAL_NAME=", reply, sizeof(reply), 2000);
            const char *name = n == ESP_OK ? std::strchr(reply, '=') : nullptr;
            finish(error_of(v != ESP_OK ? v : n), v == ESP_OK ? version : nullptr, name != nullptr ? name + 1 : nullptr);
            break;
        }
        case plat::BtAction::Mode: {
            const auto chip_mode = static_cast<esp_metalio_bt_mode_t>(mode);
            const esp_err_t err = esp_metalio_bt_audio_set_mode(chip_mode, MODE_TIMEOUT_MS);
            if (err == ESP_OK) {
                // Mode 3: the phone plays through the chip DAC and the amplifier, which must be on (stock BtAudio).
                (void)esp_metalio_bt_audio_set_pa(mode == plat::BtMode::Receive);
            }
            finish(error_of(err));
            break;
        }
        case plat::BtAction::Restart: {
            // The HAL power-cycles the chip and sets mode 1 again; then the mode it had before, as the stock.
            const esp_metalio_bt_mode_t before = esp_metalio_bt_audio_get_mode();
            esp_err_t err = esp_metalio_bt_audio_reset();
            if (err == ESP_OK && before != ESP_METALIO_BT_MODE_UNKNOWN && before != ESP_METALIO_BT_MODE_LOCAL) {
                err = esp_metalio_bt_audio_set_mode(before, MODE_TIMEOUT_MS);
            }
            if (err == ESP_OK && before == ESP_METALIO_BT_MODE_SOURCE && !addr.empty()) {
                err = reconnect(addr);
            }
            if (err == ESP_OK && before == ESP_METALIO_BT_MODE_SOURCE && !addr.empty()) {
                set_connected(addr);
            }
            ESP_LOGI(TAG, "restart: %s", esp_err_to_name(err));
            finish(error_of(err));
            break;
        }
        case plat::BtAction::Scan: {
            static esp_metalio_bt_device_t found[ESP_METALIO_BT_MAX_DEVICES];
            const int n = esp_metalio_bt_audio_scan(found, ESP_METALIO_BT_MAX_DEVICES, SCAN_TIMEOUT_MS);
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_info.devices.clear();
            for (int i = 0; i < n; ++i) {
                s_info.devices.push_back({found[i].addr, found[i].name});
            }
            xSemaphoreGive(s_mux);
            finish(esp_metalio_bt_audio_get_mode() == ESP_METALIO_BT_MODE_SOURCE ? plat::BtError::None
                   : plat::BtError::Failed);
            break;
        }
        case plat::BtAction::Connect: {
            // The page does not ask for the device already connected (an AT+CONNECT to it gets "CONNECTING" and
            // nothing more). Another one: send it and report what the chip says, never a guess.
            const esp_err_t err = esp_metalio_bt_audio_connect(addr.c_str(), CONNECT_TIMEOUT_MS);
            if (err == ESP_OK) {
                set_connected(addr);
            }
            finish(error_of(err));
            break;
        }
        case plat::BtAction::Music: // stock Bluetooth_music_mode_task: SCO off, then play/pause
        case plat::BtAction::Call: { // stock Bluetooth_call_mode_task: play/pause, then SCO on
            const bool music = action == plat::BtAction::Music;
            esp_err_t err = esp_metalio_bt_audio_send(music ? "AT+BTSCO=0" : "AT+PP=1");
            vTaskDelay(pdMS_TO_TICKS(200));
            if (err == ESP_OK) {
                err = esp_metalio_bt_audio_send(music ? "AT+PP=1" : "AT+BTSCO=1");
            }
            finish(error_of(err));
            break;
        }
        case plat::BtAction::None:
            break;
        }
    }
}

void post(plat::BtAction action, plat::BtMode mode = plat::BtMode::Unknown, const std::string &addr = std::string())
{
    if (s_mux == nullptr) {
        s_mux = xSemaphoreCreateMutex();
        if (s_mux == nullptr) {
            return;
        }
    }
    if (s_task == nullptr) {
        if (xTaskCreate(worker, "bt_page", 4096, nullptr, 4, &s_task) != pdPASS) {
            s_task = nullptr;
            return;
        }
        esp_metalio_bt_audio_set_line_callback(on_chip_line, nullptr);
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_info.busy) {
        s_info.busy = true;
        s_info.action = action;
        if (action == plat::BtAction::Mode) {
            s_info.asked = mode;
        }
        if (action == plat::BtAction::Connect || (action == plat::BtAction::Restart && !addr.empty())) {
            s_info.target = addr;
        }
        s_info.error = plat::BtError::None;
        ++s_info.changes;
        s_next = action;
        s_next_mode = mode;
        s_next_addr = addr;
        xTaskNotifyGive(s_task);
    }
    xSemaphoreGive(s_mux);
}

// The beep, as the Claw4 phone: 1 kHz for 150 ms, 10 ms fade in and out against clicks, then
// 50 ms of silence so the end of the tone leaves the DMA before I2S and the amplifier stop (120 ms without it
// sounded short).
TaskHandle_t s_beep_task;
volatile int s_beep_volume;

void beep_task(void *)
{
    constexpr int RATE = 16000, TONE = RATE * 150 / 1000, TAIL = RATE * 50 / 1000, FADE = RATE * 10 / 1000;
    constexpr int FRAMES = TONE + TAIL;
    static int16_t tone[FRAMES]; // the tail stays 0
    for (int i = 0; i < TONE; ++i) {
        const float edge = std::min(1.0f, std::min(i, TONE - 1 - i) / static_cast<float>(FADE));
        tone[i] = static_cast<int16_t>(12000.0f * edge * std::sin(2.0f * 3.14159265f * 1000.0f * i / RATE));
    }
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const esp_metalio_bt_mode_t mode = esp_metalio_bt_audio_get_mode();
        // I2S already on (Ask AI talking): left on after the beep, it is not ours to stop.
        const bool was_on = esp_metalio_bt_audio_i2s_running();
        if ((mode != ESP_METALIO_BT_MODE_LOCAL && mode != ESP_METALIO_BT_MODE_SOURCE) ||
                esp_metalio_bt_audio_i2s_start() != ESP_OK) {
            continue;
        }
        esp_metalio_bt_audio_set_volume(static_cast<uint8_t>(s_beep_volume));
        // Mode 1: the speaker amplifier only for the beep (it stays off otherwise, as the stock).
        const bool pa = mode == ESP_METALIO_BT_MODE_LOCAL && !esp_metalio_bt_audio_pa_is_on();
        if (pa) {
            (void)esp_metalio_bt_audio_set_pa(true);
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        const size_t played = esp_metalio_bt_audio_write(tone, FRAMES, 1, 500);
        vTaskDelay(pdMS_TO_TICKS(60)); // let the DMA drain before the amplifier goes off
        if (pa) {
            (void)esp_metalio_bt_audio_set_pa(false);
        }
        if (!was_on) {
            esp_metalio_bt_audio_i2s_stop();
        }
        ESP_LOGI(TAG, "beep: volume %d, mode %d, %u/%d frames", s_beep_volume, static_cast<int>(mode),
                 static_cast<unsigned>(played), FRAMES);
    }
}

} // namespace

namespace plat {

void bt_refresh() { post(BtAction::Info); }
void bt_set_mode(BtMode mode) { post(BtAction::Mode, mode); }
void bt_restart(const std::string &reconnect) { post(BtAction::Restart, BtMode::Unknown, reconnect); }
void bt_scan() { post(BtAction::Scan); }
void bt_connect(const std::string &addr) { post(BtAction::Connect, BtMode::Unknown, addr); }
void bt_music() { post(BtAction::Music); }
void bt_call() { post(BtAction::Call); }

void bt_beep(int volume)
{
    s_beep_volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    if (s_beep_task == nullptr && xTaskCreate(beep_task, "bt_beep", 3072, nullptr, 4, &s_beep_task) != pdPASS) {
        s_beep_task = nullptr;
        return;
    }
    xTaskNotifyGive(s_beep_task);
}

BtInfo bt_poll()
{
    BtInfo info;
    if (s_mux != nullptr) {
        xSemaphoreTake(s_mux, portMAX_DELAY);
        info = s_info;
        xSemaphoreGive(s_mux);
    }
    info.ready = esp_metalio_bt_audio_is_ready();
    info.connected = esp_metalio_bt_audio_is_connected(); // the chip reports drops on its own
    if (!info.connected) {
        info.connected_addr.clear();
    }
    info.heard_ms = s_heard_ms;
    if (!info.busy) {
        info.mode = static_cast<BtMode>(esp_metalio_bt_audio_get_mode());
    }
    return info;
}

} // namespace plat
