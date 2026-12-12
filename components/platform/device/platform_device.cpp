// platform.hpp on the Metalio E-Ink 4 Plus: HAL panel and the board manager devices.
#include "platform/platform.hpp"

#include <atomic>
#include <sys/stat.h>
#include <cstdarg>
#include <cerrno>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "esp_sntp.h"
#include "esp_netif_sntp.h"
#include <cstring>
#include <sys/time.h>

#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "brookesia/hal_adaptor/board_manager.h"
#include "brookesia/hal_epdiy/refresh.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_metalio/board/input_keys.h"
#include "brookesia/hal_metalio/board/input_touch.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_metalio/board/light_accel.h"
#include "brookesia/hal_metalio/board/light_frontlight.h"
#include "brookesia/hal_metalio/board/light_vibrator.h"
#include "brookesia/hal_metalio/board/power.h"
#include "brookesia/hal_metalio/board/power_battery_guard.h"
#include "brookesia/hal_metalio/board/power_charger.h"
#include "brookesia/hal_metalio/board/power_rtc.h"
#include "brookesia/hal_metalio/board/storage.h"

#include "file_server.h"
#include "wifi_net.h"
#include "sta_fetch.h"
#include "wifi_link.h"
#include "diag.hpp"
#include "radio.hpp"
#include "reader_core/util.hpp"

namespace plat {
void flash_gate(bool hold); // below
namespace {

using PanelIface = esp_brookesia::hal::display::PanelIface;
constexpr const char *TAG = "plat";
constexpr const char *NVS_NAMESPACE = "esp_reader";

esp_brookesia::hal::InterfaceHandle<PanelIface> s_panel;
SemaphoreHandle_t s_commit_go;
// A waveform and a flash write never overlap: writing (and erasing) flash stalls the cache and the panel line feed
// underruns ("commit failed: err 1024" on every refresh during an update from the card).
SemaphoreHandle_t s_flash_gate;
std::atomic<bool> s_busy{false};
std::atomic<int> s_commit_mode{0};
std::atomic<bool> s_commit_change{false};
std::atomic<bool> s_dirty_again{false};

QueueHandle_t s_keys;
QueueHandle_t s_edges; // TouchState: press and release edges, so a short tap is never lost
portMUX_TYPE s_touch_lock = portMUX_INITIALIZER_UNLOCKED;
TouchState s_touch_now;
TouchState s_touch_reported;

void *s_rtc;
void *s_charger;
int s_charge_ma = 1000;
nvs_handle_t s_nvs;
bool s_nvs_ok;
std::atomic<bool> s_battery_empty{false};
uint32_t s_last_card_check;
std::atomic<int> s_radio{0}; // plat::RadioUser holding the radio (radio.hpp)
bool s_vcom_calibrated;
std::atomic<bool> s_fetched{false};
std::string s_fetch_url;
std::string (*s_fetch_next)(const std::string &);
std::string s_reply_first;
std::string s_reply_second;
bool s_fetch_clock;
std::atomic<int> s_clock_sync{0}; // ClockSync
int32_t s_utc_offset = 7 * 3600; // seconds east of UTC
constexpr int32_t NO_OFFSET = INT32_MIN;
std::atomic<int32_t> s_net_offset{NO_OFFSET}; // from a network task; applied on the UI task by time_get()

// Dynamic frequency (stock power_hw.cc runs the panel refresh at 320 MHz too): idle at IDLE_MHZ, full speed while
// a waveform runs (its line feed underruns when slow) and for INPUT_BOOST_MS after each touch or key, so taps and
// the redraw they start stay quick. 160 MHz is the lowest idle choice of the stock power settings.
constexpr int IDLE_MHZ = 160;
constexpr uint32_t INPUT_BOOST_MS = 1500;
esp_pm_lock_handle_t s_pm_refresh;
esp_pm_lock_handle_t s_pm_input;
std::atomic<int64_t> s_boost_until_us{0};

void pm_start()
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t cfg = {};
    cfg.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    cfg.min_freq_mhz = IDLE_MHZ;
    cfg.light_sleep_enable = false;
    esp_err_t ret = esp_pm_configure(&cfg);
    if (ret == ESP_OK) {
        ret = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "epd", &s_pm_refresh);
    }
    if (ret == ESP_OK) {
        ret = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "input", &s_pm_input);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "power management: %s (CPU stays at full speed)", esp_err_to_name(ret));
        return;
    }
    ESP_LOGI(TAG, "CPU %d MHz, %d MHz when idle", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, IDLE_MHZ);
#endif
}

void pm_hold(esp_pm_lock_handle_t lock, bool on)
{
    if (lock != nullptr) {
        (void)(on ? esp_pm_lock_acquire(lock) : esp_pm_lock_release(lock));
    }
}

void boost_input()
{
    s_boost_until_us.store(esp_timer_get_time() + INPUT_BOOST_MS * 1000LL);
}

bool device_init(const char *name)
{
    const esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(name);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "device %s: %s", name, esp_err_to_name(ret));
        return false;
    }
    return true;
}

void commit_task(void *)
{
    while (true) {
        xSemaphoreTake(s_commit_go, portMAX_DELAY);
        const auto mode = s_commit_mode.load() ? PanelIface::RefreshMode::Full : PanelIface::RefreshMode::Auto;
        // The page-change waveform underruns while Wi-Fi is transmitting: use a normal refresh then (any user of the
        // radio: the hotspot, a transfer and Ask AI transmit as well as a weather request).
        if (s_commit_change.load() && s_radio.load() == 0) {
            brookesia_hal_epdiy_request_screen_change();
        }
        const int64_t t0 = esp_timer_get_time();
        pm_hold(s_pm_refresh, true);
        xSemaphoreTake(s_flash_gate, portMAX_DELAY);
        if (!s_panel->commit(mode)) {
            ESP_LOGE(TAG, "commit failed");
        }
        xSemaphoreGive(s_flash_gate);
        pm_hold(s_pm_refresh, false);
        ESP_LOGD(TAG, "commit %lld ms", static_cast<long long>((esp_timer_get_time() - t0) / 1000));
        s_busy.store(false);
    }
}

void key_cb(const esp_metalio_key_event_t *event, void *)
{
    KeyEvent out{};
    switch (event->key) {
    case ESP_METALIO_KEY_POWER:
        out.key = Key::Power;
        break;
    case ESP_METALIO_KEY_VOL_UP:
        out.key = Key::VolUp;
        break;
    case ESP_METALIO_KEY_VOL_DOWN:
        out.key = Key::VolDown;
        break;
    case ESP_METALIO_KEY_USER:
        out.key = Key::User;
        break;
    case ESP_METALIO_KEY_VK_HOME:
        out.key = Key::Home;
        break;
    case ESP_METALIO_KEY_VK_PREV:
        out.key = Key::Prev;
        break;
    case ESP_METALIO_KEY_VK_NEXT:
        out.key = Key::Next;
        break;
    default:
        return;
    }
    switch (event->type) {
    case ESP_METALIO_KEY_EVENT_DOWN:
        out.type = KeyType::Down;
        break;
    case ESP_METALIO_KEY_EVENT_SHORT:
        out.type = KeyType::Short;
        break;
    case ESP_METALIO_KEY_EVENT_LONG:
        out.type = KeyType::Long;
        break;
    case ESP_METALIO_KEY_EVENT_HOLD:
        out.type = KeyType::Hold;
        break;
    case ESP_METALIO_KEY_EVENT_UP:
        out.type = KeyType::Up;
        break;
    default:
        return;
    }
    boost_input();
    (void)xQueueSend(s_keys, &out, 0);
}

void push_edge(const TouchState &state)
{
    (void)xQueueSend(s_edges, &state, 0);
}

void touch_task(void *)
{
    TouchState last;
    bool boosted = false;
    while (true) {
        // The input lock is taken and dropped only here, so acquire and release always pair up.
        const bool want = last.pressed || esp_timer_get_time() < s_boost_until_us.load();
        if (want != boosted) {
            pm_hold(s_pm_input, want);
            boosted = want;
        }
        esp_metalio_touch_point_t point[ESP_METALIO_TOUCH_MAX_POINTS] = {};
        uint8_t count = 0;
        if (esp_metalio_touch_get_points(point, ESP_METALIO_TOUCH_MAX_POINTS, &count) == ESP_OK) {
            TouchState now = last;
            now.pressed = count > 0;
            if (now.pressed) {
                now.x = point[0].x;
                now.y = point[0].y;
            }
            if (now.pressed != last.pressed) {
                if (now.pressed && !boosted) {
                    pm_hold(s_pm_input, true); // before the edge reaches the UI
                    boosted = true;
                }
                boost_input();
                push_edge(now);
            }
            portENTER_CRITICAL(&s_touch_lock);
            s_touch_now = now;
            portEXIT_CRITICAL(&s_touch_lock);
            last = now;
        }
        vTaskDelay(pdMS_TO_TICKS(last.pressed ? 10 : 20));
    }
}

// Set the clock (and the RTC, which holds UTC) from the network. True when the time was received.
bool sync_clock()
{
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&config) != ESP_OK) {
        return false;
    }
    bool ok = false;
    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(6000)) == ESP_OK) {
        ok = true;
        const std::time_t now = std::time(nullptr);
        std::tm utc{};
        if (s_rtc != nullptr && gmtime_r(&now, &utc) != nullptr) {
            (void)esp_metalio_rtc_set_time(s_rtc, &utc);
            ESP_LOGI(TAG, "clock set from the network");
        }
    }
    esp_netif_sntp_deinit();
    return ok;
}

// The time zone of a geo-IP reply, kept for the UI task (setenv/tzset are not safe next to its localtime_r).
void take_offset(const std::string &geo_reply)
{
    int offset = 0;
    if (utc_offset_from_geo(geo_reply, offset)) {
        s_net_offset.store(offset);
    } else {
        ESP_LOGW(TAG, "clock: no time zone in the geo reply");
    }
}

void clock_work(void *)
{
    // As the stock (ntp_server.cc): the time zone of the public IP, then NTP.
    constexpr size_t SIZE = 4096;
    std::string buf(SIZE, '\0');
    if (sta_get("https://ipwho.is/", buf.data(), SIZE) || sta_get("https://ipapi.co/json/", buf.data(), SIZE)) {
        take_offset(buf.c_str());
    }
    s_clock_sync.store(static_cast<int>(sync_clock() ? ClockSync::Done : ClockSync::Failed));
}

void clock_task(void *)
{
    plat::diag_mark("clock");
    if (!sta_session(clock_work, nullptr)) {
        ESP_LOGW(TAG, "clock: no network");
        s_clock_sync.store(static_cast<int>(ClockSync::Failed));
    }
    plat::diag_check("clock");
    plat::radio_give(plat::RadioUser::Fetch);
    vTaskDelete(nullptr);
}

void fetch_work(void *)
{
    constexpr size_t SIZE = 4096;
    std::string buf(SIZE, '\0');
    if (!sta_get(s_fetch_url.c_str(), buf.data(), SIZE) &&
            !sta_get("https://ipapi.co/json/", buf.data(), SIZE)) {
        ESP_LOGW(TAG, "weather: first request failed");
        return;
    }
    s_reply_first = buf.c_str();
    const std::string url = s_fetch_next(s_reply_first);
    if (url.empty() || !sta_get(url.c_str(), buf.data(), SIZE)) {
        ESP_LOGW(TAG, "weather: forecast request failed");
        return;
    }
    s_reply_second = buf.c_str();
    s_fetched.store(true);
    if (s_fetch_clock) {
        take_offset(s_reply_first);
        sync_clock();
    }
}

void fetch_task(void *)
{
    plat::diag_mark("weather");
    if (!sta_session(fetch_work, nullptr)) {
        ESP_LOGW(TAG, "weather: no network");
    }
    plat::diag_check("weather");
    plat::radio_give(plat::RadioUser::Fetch);
    vTaskDelete(nullptr);
}

void battery_cb(const esp_metalio_battery_guard_info_t *info, void *)
{
    if (info->event == ESP_METALIO_BATTERY_GUARD_EVENT_PENDING) {
        s_battery_empty.store(true);
    }
}

void nvs_start()
{
    // Never erased: the partition also holds data of other firmwares.
    const esp_err_t ret = nvs_flash_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS init: %s (settings will not be kept)", esp_err_to_name(ret));
        return;
    }
    s_nvs_ok = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs) == ESP_OK;
}

// As the stock firmware: the RTC holds UTC, the time zone offset is stored by the stock app in NVS "clock".
void apply_time_zone()
{
    const int32_t magnitude = std::abs(s_utc_offset);
    char tz[32];
    // The POSIX TZ sign is the opposite of the UTC offset.
    std::snprintf(tz, sizeof(tz), "UTC%c%d:%02d", s_utc_offset < 0 ? '+' : '-', static_cast<int>(magnitude / 3600),
                  static_cast<int>(magnitude / 60 % 60));
    setenv("TZ", tz, 1);
    tzset();
    ESP_LOGI(TAG, "time zone %s", tz);
}

void load_time_zone()
{
    nvs_handle_t clock;
    if (s_nvs_ok && nvs_open("clock", NVS_READONLY, &clock) == ESP_OK) {
        int32_t offset = 0;
        if (nvs_get_i32(clock, "offset", &offset) == ESP_OK && offset >= UTC_OFFSET_MIN && offset <= UTC_OFFSET_MAX) {
            s_utc_offset = offset;
        }
        nvs_close(clock);
    }
    apply_time_zone();
}

void store_time_zone(int32_t offset)
{
    if (offset == s_utc_offset || offset < UTC_OFFSET_MIN || offset > UTC_OFFSET_MAX) {
        return;
    }
    s_utc_offset = offset;
    apply_time_zone();
    nvs_handle_t clock;
    if (s_nvs_ok && nvs_open("clock", NVS_READWRITE, &clock) == ESP_OK) {
        (void)nvs_set_i32(clock, "offset", offset);
        (void)nvs_erase_key(clock, "timezone"); // the stock zone name, no longer true for a zone set here
        (void)nvs_commit(clock);
        nvs_close(clock);
    }
}

void clock_from_rtc()
{
    std::tm t{};
    bool valid = false;
    if (s_rtc != nullptr && esp_metalio_rtc_get_time(s_rtc, &t, &valid) == ESP_OK && valid) {
        t.tm_isdst = 0;
        const timeval tv = {.tv_sec = std::mktime(&t) + s_utc_offset, .tv_usec = 0};
        settimeofday(&tv, nullptr);
    }
}

} // namespace

void usb_drive_init(); // usb_drive.cpp

bool init()
{
    usb_drive_init(); // the USB port on USB-Serial/JTAG first, as the stock board init
    pm_start();
    nvs_start();
    s_keys = xQueueCreate(16, sizeof(KeyEvent));
    s_edges = xQueueCreate(8, sizeof(TouchState));
    s_commit_go = xSemaphoreCreateBinary();
    s_flash_gate = xSemaphoreCreateMutex();
    wifi_link_set_refresh_gate(flash_gate); // no refresh while the radio starts

    (void)device_init("board_boot");
    (void)device_init("io_expander");
    // As the stock firmware: the panel's calibrated VCOM is stored in the Bluetooth chip (slot 470). Its board
    // device reads it at init and hands it to the panel driver, which must not be started before.
    (void)device_init("bt_audio");
    s_vcom_calibrated = esp_metalio_panel_get_vcom_mv(0) != 0; // set only when the record was read
    ESP_LOGI(TAG, "VCOM %d mV", esp_metalio_panel_get_vcom_mv(CONFIG_BROOKESIA_HAL_EPDIY_VCOM_MV));
    s_panel = esp_brookesia::hal::acquire_first_interface<PanelIface>();
    if (!s_panel) {
        ESP_LOGE(TAG, "no display panel");
        return false;
    }
    xTaskCreate(commit_task, "epd_commit", 8192, nullptr, configMAX_PRIORITIES - 3, nullptr);

    if (device_init("keys")) {
        (void)esp_metalio_keys_add_callback(key_cb, nullptr);
    }
    if (device_init("touch")) {
        xTaskCreate(touch_task, "touch_feed", 4096, nullptr, 5, nullptr);
    }
    if (device_init("fuel_gauge") && device_init("charger")) {
        (void)esp_metalio_battery_guard_add_callback(battery_cb, nullptr);
        (void)brookesia_hal_board_manager_get_device_handle("charger", &s_charger);
        // As the stock MetalioPower_Init: the saved current (default 1 A) is applied at every boot.
        const int saved = std::atoi(pref_get("charge_ma", "1000").c_str());
        s_charge_ma = (saved == 500 || saved == 1500) ? saved : 1000;
        if (s_charger == nullptr ||
                esp_metalio_charger_set_current_ma(s_charger, static_cast<uint32_t>(s_charge_ma)) != ESP_OK) {
            ESP_LOGW(TAG, "charge current not applied");
            s_charge_ma = 0; // unknown: the page then marks no choice
        }
    }
    if (device_init("rtc")) {
        (void)brookesia_hal_board_manager_get_device_handle("rtc", &s_rtc);
    }
    load_time_zone();
    clock_from_rtc();
    (void)device_init("fs_sdcard");
    log_to_card(std::atoi(pref_get("log_card", "0").c_str()) != 0);
    (void)device_init("frontlight");
    (void)device_init("vibrator");
    return true;
}

namespace {
uint8_t *s_mirror = nullptr; // copy of every flushed pixel, for the console "shot" command
}

const uint8_t *screen_mirror() { return s_mirror; }

void display_flush(int x1, int y1, int x2, int y2, const uint8_t *gray8)
{
    if (s_mirror == nullptr) {
        s_mirror = static_cast<uint8_t *>(heap_caps_calloc(SCREEN_W * SCREEN_H, 1, MALLOC_CAP_SPIRAM));
    }
    if (s_mirror != nullptr) {
        for (int y = y1; y < y2; ++y) {
            std::memcpy(&s_mirror[y * SCREEN_W + x1], gray8 + (y - y1) * (x2 - x1), x2 - x1);
        }
    }
    if (!s_panel->draw_bitmap(x1, y1, x2, y2, gray8)) {
        ESP_LOGE(TAG, "draw failed");
    }
}

void display_commit(Refresh mode, bool screen_change)
{
    s_commit_mode.store(mode == Refresh::Full ? 1 : 0);
    s_commit_change.store(screen_change);
    s_busy.store(true);
    xSemaphoreGive(s_commit_go);
}

bool display_busy() { return s_busy.load(); }

void display_wait_idle()
{
    while (s_busy.load()) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

TouchState touch_read()
{
    TouchState t;
    if (xQueueReceive(s_edges, &t, 0) == pdTRUE) {
        t.more = uxQueueMessagesWaiting(s_edges) > 0;
        s_touch_reported = t;
        return t;
    }
    portENTER_CRITICAL(&s_touch_lock);
    t = s_touch_now;
    portEXIT_CRITICAL(&s_touch_lock);
    s_touch_reported = t;
    return t;
}

bool poll_key(KeyEvent &event) { return xQueueReceive(s_keys, &event, 0) == pdTRUE; }

void inject_key(Key key, KeyType type)
{
    const KeyEvent e = {key, type};
    (void)xQueueSend(s_keys, &e, 0);
}

void inject_tap(int x, int y)
{
    TouchState t;
    t.x = x;
    t.y = y;
    t.pressed = true;
    portENTER_CRITICAL(&s_touch_lock);
    s_touch_now = t;
    portEXIT_CRITICAL(&s_touch_lock);
    push_edge(t);
    vTaskDelay(pdMS_TO_TICKS(5));
    t.pressed = false;
    push_edge(t);
    portENTER_CRITICAL(&s_touch_lock);
    s_touch_now = t;
    portEXIT_CRITICAL(&s_touch_lock);
}

void vibrate(uint32_t ms) { (void)esp_metalio_vibrator_pulse(ms); }

void light_set(int brightness, int warmth)
{
    (void)esp_metalio_frontlight_set(static_cast<uint8_t>(brightness), static_cast<uint8_t>(warmth));
    (void)esp_metalio_frontlight_set_on(brightness > 0);
}

bool black_depth_available() { return !s_vcom_calibrated; }

bool black_depth_set(int level)
{
    static const int MV[] = {1200, 1600, 2000}; // stock kBlackDepthMv
    if (s_vcom_calibrated || level < 0 || level > 2) {
        return false;
    }
    const esp_err_t ret = esp_metalio_panel_set_vcom_mv(MV[level]);
    ESP_LOGI(TAG, "black depth %d: VCOM %d mV (%s)", level, MV[level], esp_err_to_name(ret));
    return ret == ESP_OK;
}

bool time_get(std::tm &out)
{
    const int32_t net = s_net_offset.exchange(NO_OFFSET);
    if (net != NO_OFFSET) {
        store_time_zone(net);
    }
    const std::time_t now = std::time(nullptr);
    localtime_r(&now, &out);
    return out.tm_year >= 124; // 2024 or later: the clock was set
}

int utc_offset() { return s_utc_offset; }

void utc_offset_set(int seconds) { store_time_zone(seconds); }

void time_set(const std::tm &local)
{
    std::tm copy = local;
    const timeval tv = {.tv_sec = std::mktime(&copy), .tv_usec = 0};
    settimeofday(&tv, nullptr);
    std::tm utc{};
    if (s_rtc != nullptr && gmtime_r(&tv.tv_sec, &utc) != nullptr) {
        (void)esp_metalio_rtc_set_time(s_rtc, &utc);
    }
}

Battery battery_get()
{
    Battery out;
    esp_metalio_battery_guard_state_t state = {};
    if (esp_metalio_battery_guard_get_state(&state) == ESP_OK && state.voltage_mv > 0) {
        out.percent = state.level_pct;
        out.charging = state.input_power && state.current_ma > 0;
        out.voltage_mv = state.voltage_mv;
        out.current_ma = state.current_ma;
    }
    return out;
}

bool battery_empty() { return s_battery_empty.exchange(false); }

int charge_current_ma() { return s_charge_ma; }

bool set_charge_current_ma(int ma)
{
    if (s_charger == nullptr || (ma != 500 && ma != 1000 && ma != 1500)) {
        return false;
    }
    if (esp_metalio_charger_set_current_ma(s_charger, static_cast<uint32_t>(ma)) != ESP_OK) {
        // As stock: put the previous current back.
        if (s_charge_ma != 0) {
            (void)esp_metalio_charger_set_current_ma(s_charger, static_cast<uint32_t>(s_charge_ma));
        }
        return false;
    }
    s_charge_ma = ma;
    pref_set("charge_ma", std::to_string(ma));
    return true;
}

Wake sleep(uint32_t timer_s)
{
    // A weather / clock request or a scan runs with the radio on: let it end first (it gives up within about 40 s;
    // the standby page is already shown). Sleeping under it froze the request with the radio started.
    for (int i = 0; radio_user() == RadioUser::Fetch && i < 450; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (radio_user() == RadioUser::Fetch) {
        ESP_LOGW(TAG, "sleep: a network request still runs");
    }
    display_wait_idle();
    diag_mark("sleep");
    esp_metalio_power_sleep_config_t config = ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT();
    config.timer_ms = timer_s * 1000;
    uint32_t causes = 0;
    (void)esp_metalio_touch_pause(true);
    const esp_err_t ret = esp_metalio_power_light_sleep(&config, &causes);
    (void)esp_metalio_touch_pause(false);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "light sleep: %s", esp_err_to_name(ret));
        return Wake::Failed;
    }
    ESP_LOGI(TAG, "woke, causes 0x%lx", static_cast<unsigned long>(causes));
    // The card was unmounted for the sleep and mounted again: every FILE* open before is dead.
    rc::filesInvalidate();
    clock_from_rtc();
    diag_check("sleep");
    return (causes & (1UL << ESP_SLEEP_WAKEUP_TIMER)) ? Wake::Timer : Wake::Key;
}

// update.cpp: hold while writing a piece of flash (waits for a refresh in progress).
void flash_gate(bool hold)
{
    if (s_flash_gate != nullptr) {
        (void)(hold ? xSemaphoreTake(s_flash_gate, portMAX_DELAY) : xSemaphoreGive(s_flash_gate));
    }
}

// Before esp_restart(): no USB drive, no refresh running, and the card unmounted with its host released, so the card
// is left idle (after the restart of the first update from the card, the card answered CMD8 with CRC errors until the
// device was powered off).
void restart_prepare()
{
    usb_drive_stop(true);
    display_wait_idle();
    if (esp_metalio_storage_claim(ESP_METALIO_STORAGE_OWNER_USB_MSC) != ESP_OK) {
        ESP_LOGW(TAG, "restart: the card could not be unmounted first");
    }
}

void power_off()
{
    usb_drive_stop(true); // the card back to its FAT, the port back to USB-Serial/JTAG
    display_wait_idle();
    const esp_err_t ret = esp_metalio_power_off(ESP_METALIO_POWER_OFF_PULSE);
    ESP_LOGW(TAG, "power off returned: %s", esp_err_to_name(ret));
}

uint32_t millis() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

bool sd_mounted()
{
    // No card-detect pin: ask the card now and then. A mounted card is asked every 5 s (cheap status read). With
    // no card each ask is a mount attempt that stalls the UI, so the wait doubles up to a minute: a card put in
    // shows within 60 s.
    static uint32_t wait_ms = 5000;
    if (millis() - s_last_card_check > wait_ms) {
        s_last_card_check = millis();
        (void)esp_metalio_storage_check();
        wait_ms = esp_metalio_storage_is_mounted() ? 5000 : std::min<uint32_t>(wait_ms * 2, 60000);
    }
    return esp_metalio_storage_is_mounted();
}

std::string sd_root() { return "/sdcard"; }

bool sd_space(uint64_t &total, uint64_t &free_bytes)
{
    return esp_vfs_fat_info("/sdcard", &total, &free_bytes) == ESP_OK;
}

std::string pref_get(const std::string &key, const std::string &fallback)
{
    if (!s_nvs_ok) {
        return fallback;
    }
    size_t len = 0;
    if (nvs_get_str(s_nvs, key.c_str(), nullptr, &len) != ESP_OK || len == 0) {
        return fallback;
    }
    std::string value(len, '\0');
    if (nvs_get_str(s_nvs, key.c_str(), value.data(), &len) != ESP_OK) {
        return fallback;
    }
    value.resize(len - 1);
    return value;
}

void pref_set(const std::string &key, const std::string &value)
{
    if (!s_nvs_ok || pref_get(key, "\x01") == value) {
        return;
    }
    esp_err_t ret = nvs_set_str(s_nvs, key.c_str(), value.c_str());
    if (ret == ESP_OK) {
        ret = nvs_commit(s_nvs);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "save %s: %s", key.c_str(), esp_err_to_name(ret));
    }
}

namespace {

std::atomic<int> s_scan_state{0}; // 0 idle, 1 running, 2 done
std::vector<plat::WifiSeen> s_scan_result;

void scan_task(void *)
{
    std::vector<plat::WifiSeen> found;
    char names[16][33];
    bool open[16] = {};
    const size_t n = sta_scan(names, open, 16);
    for (size_t i = 0; i < n; ++i) {
        found.push_back({names[i], open[i]});
    }
    s_scan_result = std::move(found);
    s_scan_state.store(2);
    plat::radio_give(plat::RadioUser::Fetch);
    vTaskDelete(nullptr);
}

std::vector<std::pair<std::string, std::string>> stored_networks()
{
    std::vector<std::pair<std::string, std::string>> out;
    const std::string list = pref_get("wifi_list", "");
    size_t at = 0;
    while (at < list.size()) {
        const size_t end = std::min(list.find('\n', at), list.size());
        const std::string line = list.substr(at, end - at);
        const size_t tab = line.find('\t');
        if (tab != std::string::npos) {
            out.emplace_back(line.substr(0, tab), line.substr(tab + 1));
        }
        at = end + 1;
    }
    return out;
}

void store_networks(const std::vector<std::pair<std::string, std::string>> &list)
{
    std::string text;
    for (const auto &n : list) {
        text += (text.empty() ? "" : "\n") + n.first + "\t" + n.second;
    }
    pref_set("wifi_list", text);
}

} // namespace

bool wifi_scan_start()
{
    if (!radio_take(RadioUser::Fetch)) {
        return false;
    }
    s_scan_state.store(1);
    if (xTaskCreate(scan_task, "wifi_scan", 6144, nullptr, 3, nullptr) != pdPASS) {
        s_scan_state.store(0);
        radio_give(RadioUser::Fetch);
        return false;
    }
    return true;
}

bool wifi_scan_take(std::vector<WifiSeen> &nets)
{
    if (s_scan_state.load() != 2) {
        return false;
    }
    nets = s_scan_result;
    s_scan_state.store(0);
    return true;
}

std::vector<std::string> wifi_saved()
{
    std::vector<std::string> out;
    for (const auto &n : stored_networks()) {
        out.push_back(n.first);
    }
    return out;
}

void wifi_forget(const std::string &ssid)
{
    auto list = stored_networks();
    for (size_t i = list.size(); i-- > 0;) {
        if (list[i].first == ssid) {
            list.erase(list.begin() + i);
        }
    }
    store_networks(list);
}

void wifi_save(const std::string &ssid, const std::string &password)
{
    if (ssid.empty() || ssid.size() > 32 || password.size() > 64) {
        return;
    }
    wifi_forget(ssid);
    auto list = stored_networks();
    list.insert(list.begin(), {ssid, password});
    if (list.size() > 5) {
        list.resize(5);
    }
    store_networks(list);
}

bool web_fetch_start(const std::string &geo_url, std::string (*next_url)(const std::string &), bool set_clock)
{
    if (!radio_take(RadioUser::Fetch)) {
        return false;
    }
    s_fetch_clock = set_clock;
    s_fetched.store(false);
    s_fetch_url = geo_url;
    s_fetch_next = next_url;
    if (xTaskCreate(fetch_task, "web_fetch", 8192, nullptr, 3, nullptr) != pdPASS) {
        radio_give(RadioUser::Fetch);
        return false;
    }
    return true;
}

namespace {
int s_accel = 0; // 0 not tried, 1 ready, -1 missing
bool s_motion_on = false;
}

bool motion_start()
{
    if (s_accel == 0) {
        s_accel = device_init("accel") ? 1 : -1;
    }
    if (s_accel < 0) {
        return false;
    }
    s_motion_on = esp_metalio_accel_set_sampling(true) == ESP_OK;
    return s_motion_on;
}

void motion_stop()
{
    if (s_accel > 0 && s_motion_on) {
        (void)esp_metalio_accel_set_sampling(false);
    }
    s_motion_on = false;
}

bool motion_read(int &x, int &y, int &z)
{
    if (!s_motion_on) {
        return false;
    }
    int16_t ax = 0, ay = 0, az = 0;
    esp_err_t ret = esp_metalio_accel_read_mg(&ax, &ay, &az);
    if (ret == ESP_ERR_INVALID_STATE) {
        // Sampling is switched off around light sleep: start it again.
        if (esp_metalio_accel_set_sampling(true) != ESP_OK) {
            return false;
        }
        ret = esp_metalio_accel_read_mg(&ax, &ay, &az);
    }
    if (ret != ESP_OK) {
        return false;
    }
    x = ax;
    y = ay;
    z = az;
    return true;
}

bool clock_sync_start()
{
    if (!radio_take(RadioUser::Fetch)) {
        return false;
    }
    s_clock_sync.store(static_cast<int>(ClockSync::Running));
    if (xTaskCreate(clock_task, "clock_sync", 6144, nullptr, 3, nullptr) != pdPASS) {
        s_clock_sync.store(static_cast<int>(ClockSync::Failed));
        radio_give(RadioUser::Fetch);
        return false;
    }
    return true;
}

ClockSync clock_sync_status() { return static_cast<ClockSync>(s_clock_sync.load()); }

bool web_fetch_take(std::string &first_reply, std::string &second_reply)
{
    if (!s_fetched.exchange(false)) {
        return false;
    }
    first_reply = s_reply_first;
    second_reply = s_reply_second;
    return true;
}

bool net_start(NetInfo &info)
{
    // One user of the radio at a time: a weather request, or a transfer / Ask AI session still stopping, ends first.
    bool taken = false;
    for (int i = 0; !(taken = radio_take(RadioUser::Hotspot)) && i < 300; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!taken) {
        ESP_LOGW(TAG, "hotspot: the radio stayed busy (user %d)", s_radio.load());
        return false;
    }
    if (esp_metalio_storage_claim(ESP_METALIO_STORAGE_OWNER_WIFI) != ESP_OK) {
        radio_give(RadioUser::Hotspot);
        return false;
    }
    diag_mark("hotspot");
    ESP_LOGI(TAG, "internal free before Wi-Fi: %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    const std::string kept = pref_get("ap_pass", "");
    if (!wifi_net_start(kept.c_str()) || !file_server_start()) {
        net_stop();
        return false;
    }
    wifi_net_status_t status;
    wifi_net_get(&status);
    if (kept != status.password) { // first start, or after net_new_password(): keep the new one
        pref_set("ap_pass", status.password);
    }
    info.url = "http://192.168.4.1/";
    net_poll(info);
    ESP_LOGI(TAG, "internal free with Wi-Fi: %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

void net_poll(NetInfo &info)
{
    wifi_net_status_t status;
    wifi_net_get(&status);
    info.ssid = status.ssid;
    info.password = status.password;
    info.clients = status.clients;
    info.unused_s = static_cast<uint32_t>((esp_timer_get_time() - file_server_last_activity_us()) / 1000000);
}

void net_stop()
{
    if (radio_user() != RadioUser::Hotspot) {
        return;
    }
    file_server_stop();
    wifi_net_stop();
    (void)esp_metalio_storage_release(ESP_METALIO_STORAGE_OWNER_WIFI);
    radio_give(RadioUser::Hotspot);
    ESP_LOGI(TAG, "Wi-Fi off, internal free: %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    diag_check("hotspot");
}

void net_new_password() { pref_set("ap_pass", ""); }

WifiLink wifi_link() { return static_cast<WifiLink>(wifi_link_get()); }

bool radio_take(RadioUser who)
{
    int expected = 0;
    return s_radio.compare_exchange_strong(expected, static_cast<int>(who));
}

void radio_give(RadioUser who)
{
    int expected = static_cast<int>(who);
    if (!s_radio.compare_exchange_strong(expected, 0)) {
        ESP_LOGW(TAG, "radio: user %d gives back, but %d holds it", static_cast<int>(who), expected);
    }
}

RadioUser radio_user() { return static_cast<RadioUser>(s_radio.load()); }

extern const uint8_t sans_start[] asm("_binary_BeVietnamPro_Regular_ttf_start");
extern const uint8_t sans_end[] asm("_binary_BeVietnamPro_Regular_ttf_end");
extern const uint8_t bold_start[] asm("_binary_BeVietnamPro_SemiBold_ttf_start");
extern const uint8_t bold_end[] asm("_binary_BeVietnamPro_SemiBold_ttf_end");
extern const uint8_t serif_start[] asm("_binary_NotoSerif_Regular_ttf_start");
extern const uint8_t serif_end[] asm("_binary_NotoSerif_Regular_ttf_end");
extern const uint8_t italic_start[] asm("_binary_NotoSerif_Italic_ttf_start");
extern const uint8_t italic_end[] asm("_binary_NotoSerif_Italic_ttf_end");

const uint8_t *asset(Asset id, size_t &size)
{
    const uint8_t *start = sans_start;
    const uint8_t *end = sans_end;
    if (id == Asset::FontSansBold) {
        start = bold_start;
        end = bold_end;
    } else if (id == Asset::FontSerif) {
        start = serif_start;
        end = serif_end;
    } else if (id == Asset::FontSerifItalic) {
        start = italic_start;
        end = italic_end;
    }
    size = static_cast<size_t>(end - start);
    return start;
}

// --- device log on the card (stock log tab) -----------------------------------------------------------------
// The log hook only copies lines into a RAM ring; a task appends the ring to the file once a second, so no
// logging task ever touches the card or needs more stack.
namespace {
constexpr size_t LOG_RING = 8 * 1024;
constexpr long LOG_MAX = 1024 * 1024; // then the file moves to metalio_logs.old.txt
const char *const LOG_DIR = "/sdcard/metalio/e-ink/logs";
const char *const LOG_FILE = "/sdcard/metalio/e-ink/logs/metalio_logs.txt";
const char *const LOG_OLD = "/sdcard/metalio/e-ink/logs/metalio_logs.old.txt";
char *s_log_ring = nullptr;  // PSRAM, taken only once the log is turned on
char *s_log_chunk = nullptr; // the writer's copy, PSRAM
size_t s_log_head = 0, s_log_used = 0;
portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
std::atomic<bool> s_log_on{false};
vprintf_like_t s_log_serial = nullptr;
SemaphoreHandle_t s_log_file = nullptr; // the writer and log_clear

int log_hook(const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    const int n = s_log_serial != nullptr ? s_log_serial(format, args) : vprintf(format, args);
    if (s_log_on.load() && !xPortInIsrContext()) {
        char line[160];
        const int len = vsnprintf(line, sizeof(line), format, copy);
        const size_t count = len < 0 ? 0 : std::min(static_cast<size_t>(len), sizeof(line) - 1);
        portENTER_CRITICAL(&s_log_mux);
        for (size_t i = 0; i < count && s_log_used < LOG_RING; ++i) { // a full ring drops the rest
            s_log_ring[(s_log_head + s_log_used) % LOG_RING] = line[i];
            ++s_log_used;
        }
        portEXIT_CRITICAL(&s_log_mux);
    }
    va_end(copy);
    return n;
}

void log_writer(void *)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        portENTER_CRITICAL(&s_log_mux);
        const size_t count = s_log_used;
        for (size_t i = 0; i < count; ++i) {
            s_log_chunk[i] = s_log_ring[(s_log_head + i) % LOG_RING];
        }
        s_log_head = (s_log_head + count) % LOG_RING;
        s_log_used = 0;
        portEXIT_CRITICAL(&s_log_mux);
        if (count == 0 || !s_log_on.load() || !sd_mounted()) {
            continue;
        }
        xSemaphoreTake(s_log_file, portMAX_DELAY);
        mkdir("/sdcard/metalio", 0775);
        mkdir("/sdcard/metalio/e-ink", 0775);
        mkdir(LOG_DIR, 0775);
        if (FILE *f = std::fopen(LOG_FILE, "a")) {
            std::fwrite(s_log_chunk, 1, count, f);
            const long size = std::ftell(f);
            std::fclose(f);
            if (size > LOG_MAX) {
                std::remove(LOG_OLD);
                std::rename(LOG_FILE, LOG_OLD);
            }
        }
        xSemaphoreGive(s_log_file);
    }
}
} // namespace

void log_to_card(bool on)
{
    if (on && s_log_file == nullptr) {
        s_log_ring = static_cast<char *>(heap_caps_malloc(LOG_RING, MALLOC_CAP_SPIRAM));
        s_log_chunk = static_cast<char *>(heap_caps_malloc(LOG_RING, MALLOC_CAP_SPIRAM));
        if (s_log_ring == nullptr || s_log_chunk == nullptr) {
            ESP_LOGE(TAG, "no memory for the card log");
            heap_caps_free(s_log_ring);
            heap_caps_free(s_log_chunk);
            s_log_ring = s_log_chunk = nullptr;
            return;
        }
        s_log_file = xSemaphoreCreateMutex();
        s_log_serial = esp_log_set_vprintf(log_hook);
        xTaskCreate(log_writer, "log_card", 4096, nullptr, 2, nullptr);
    }
    s_log_on.store(on);
}

// usb_drive.cpp: no card log write may be running while the card is handed to the USB drive.
void card_log_hold(bool on)
{
    if (s_log_file != nullptr) {
        (void)(on ? xSemaphoreTake(s_log_file, portMAX_DELAY) : xSemaphoreGive(s_log_file));
    }
}

bool log_clear()
{
    if (!sd_mounted()) {
        return false;
    }
    if (s_log_file != nullptr) {
        xSemaphoreTake(s_log_file, portMAX_DELAY);
    }
    std::remove(LOG_OLD);
    const bool ok = std::remove(LOG_FILE) == 0 || errno == ENOENT;
    if (s_log_file != nullptr) {
        xSemaphoreGive(s_log_file);
    }
    return ok;
}

} // namespace plat
extern "C" const char *esp_reader_build_time; // build_stamp.c, written at every build
extern "C" const char *esp_reader_git;        // "75ed1e9" or "75ed1e9-dirty"; empty outside a git checkout
namespace plat {

About about()
{
    About a;
    const esp_app_desc_t *app = esp_app_get_description();
    a.firmware = app->version; // 0.2.0-75ed1e9-dirty: short enough for one row
    if (esp_reader_git[0] != '\0') {
        a.firmware += std::string("-") + esp_reader_git;
    }
    a.build = esp_reader_build_time;
    esp_chip_info_t chip = {};
    esp_chip_info(&chip);
    a.chip = CONFIG_IDF_TARGET; // the model enum has no name helper; the build target is the chip
    for (char &c : a.chip) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    a.chip += " rev " + std::to_string(chip.revision / 100) + "." + std::to_string(chip.revision % 100);
    a.cores = chip.cores;
    uint32_t flash = 0;
    if (esp_flash_get_size(nullptr, &flash) == ESP_OK) {
        a.flash_mb = static_cast<int>(flash / (1024 * 1024));
    }
    a.psram_mb = static_cast<int>(esp_psram_get_size() / (1024 * 1024));
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char text[24];
    std::snprintf(text, sizeof(text), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    a.mac = text;
    a.model = "Metalio E-Ink 4 Plus";
    return a;
}

std::string device_info()
{
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    const esp_app_desc_t *app = esp_app_get_description();
    char text[400];
    std::snprintf(text, sizeof(text),
                  "esp_reader %s\n%s %s\nESP-IDF %s\nMetalio E-Ink 4 Plus (ESP32-S31)\nMAC %02X:%02X:%02X:%02X:%02X:%02X\n"
                  "RAM free: %u KB internal, %u KB PSRAM\nVCOM: -%d mV",
                  app->version, app->date, app->time, esp_get_idf_version(), mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                  (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                  (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                  esp_metalio_panel_get_vcom_mv(CONFIG_BROOKESIA_HAL_EPDIY_VCOM_MV));
    return text;
}

} // namespace plat
