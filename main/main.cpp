// esp_reader: e-reader firmware for the Metalio E-Ink 4 Plus.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>

#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

#include "brookesia/hal_metalio/board/audio.h"
#include "platform/platform.hpp"
#include "saved_wifi.h"
#include "screens/screens.hpp"

namespace plat {
// Test hooks of the device platform (serial console).
void inject_key(Key key, KeyType type);
void inject_tap(int x, int y);
const uint8_t *screen_mirror(); // what LVGL last drew, 8-bit gray, SCREEN_W x SCREEN_H
void diag_poll();                // platform/device/diag.hpp
void diag_dump(const char *why);
} // namespace plat

namespace {

constexpr const char *TAG = "esp_reader";

void log_memory(const char *when)
{
    ESP_LOGI(TAG, "%s: internal free %u (min %u, largest %u), PSRAM free %u", when,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

#if CONFIG_ESP_READER_CONSOLE // development only (main/Kconfig.projbuild)
int cmd_tap(int argc, char **argv)
{
    if (argc != 3) {
        std::puts("usage: tap <x> <y>");
        return 1;
    }
    plat::inject_tap(std::atoi(argv[1]), std::atoi(argv[2]));
    return 0;
}

int cmd_key(int argc, char **argv)
{
    static const struct {
        const char *name;
        plat::Key key;
    } keys[] = {{"power", plat::Key::Power}, {"volup", plat::Key::VolUp}, {"voldown", plat::Key::VolDown},
        {"user", plat::Key::User}, {"home", plat::Key::Home}, {"prev", plat::Key::Prev}, {"next", plat::Key::Next},
    };
    if (argc >= 2) {
        const char *how = argc > 2 ? argv[2] : "";
        const plat::KeyType type = std::strcmp(how, "long") == 0 ? plat::KeyType::Long
                                   : std::strcmp(how, "up") == 0 ? plat::KeyType::Up : plat::KeyType::Short;
        for (const auto &k : keys) {
            if (std::strcmp(argv[1], k.name) == 0) {
                plat::inject_key(k.key, type);
                return 0;
            }
        }
    }
    std::puts("usage: key power|volup|voldown|user|home|prev|next [long|up]");
    return 1;
}

int cmd_stat(int, char **)
{
    log_memory("stat");
    const plat::Battery bat = plat::battery_get();
    ESP_LOGI(TAG, "battery %d%% charging=%d, card=%d, up %lu s", bat.percent, bat.charging, plat::sd_mounted(),
             (unsigned long)(plat::millis() / 1000));
    return 0;
}

// mem: the tasks and every used internal RAM block of 2 KB or more (platform/device/diag.hpp).
int cmd_mem(int, char **)
{
    plat::diag_dump("mem");
    return 0;
}

// nosaved on|off: the saved networks match nothing on the air (as out of range), RAM only.
int cmd_nosaved(int argc, char **argv)
{
    const bool on = argc > 1 && std::strcmp(argv[1], "on") == 0;
    if (argc < 2 || (!on && std::strcmp(argv[1], "off") != 0)) {
        std::puts("nosaved on|off");
        return 1;
    }
    saved_wifi_hide(on);
    ESP_LOGI(TAG, "saved networks %s", on ? "hidden (test)" : "back");
    return 0;
}

// bt ver | name | state | mode <1|2|3|5> | key <KEY>: Bluetooth chip checks over the cable (no page yet).
int cmd_bt(int argc, char **argv)
{
    if (!esp_metalio_bt_audio_is_ready()) {
        std::puts("BT not ready");
        return 1;
    }
    char text[96] = "";
    esp_err_t err = ESP_ERR_INVALID_ARG;
    const char *what = argc > 1 ? argv[1] : "";
    if (std::strcmp(what, "ver") == 0) {
        err = esp_metalio_bt_audio_query_version(text, sizeof(text), 2000);
    } else if (std::strcmp(what, "name") == 0) {
        err = esp_metalio_bt_audio_exchange("AT+GLBN=1", "AT+LOCAL_NAME=", text, sizeof(text), 2000);
    } else if (std::strcmp(what, "state") == 0) {
        err = ESP_OK;
    } else if (std::strcmp(what, "mode") == 0 && argc > 2) {
        const uint32_t start = plat::millis();
        err = esp_metalio_bt_audio_set_mode(static_cast<esp_metalio_bt_mode_t>(std::atoi(argv[2])), 5000);
        std::snprintf(text, sizeof(text), "%lu ms", static_cast<unsigned long>(plat::millis() - start));
    } else if (std::strcmp(what, "key") == 0 && argc > 2) {
        err = esp_metalio_bt_audio_hid_key(argv[2], 3000);
    } else {
        std::puts("usage: bt ver|name|state|mode <1|2|3|5>|key <KEY>");
        return 1;
    }
    std::printf("BT %s: %s %s | mode %d connected %d pa %d\n", what, esp_err_to_name(err), text,
                static_cast<int>(esp_metalio_bt_audio_get_mode()), esp_metalio_bt_audio_is_connected() ? 1 : 0,
                esp_metalio_bt_audio_pa_is_on() ? 1 : 0);
    return err == ESP_OK ? 0 : 1;
}

std::atomic<bool> s_dump_ui{false};

void print_labels(lv_obj_t *obj)
{
    if (lv_obj_check_type(obj, &lv_label_class)) {
        std::printf("[%s] ", lv_label_get_text(obj));
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        print_labels(lv_obj_get_child(obj, i));
    }
}

// Printed by the UI task: LVGL must not be read from the console task.
int cmd_ui(int, char **)
{
    s_dump_ui = true;
    return 0;
}

bool decode(const char *text, std::string &out)
{
    size_t len = 0;
    out.resize(std::strlen(text));
    if (mbedtls_base64_decode(reinterpret_cast<unsigned char *>(out.data()), out.size(), &len,
                              reinterpret_cast<const unsigned char *>(text), std::strlen(text)) != 0) {
        return false;
    }
    out.resize(len);
    return true;
}

// put <name in base64> new|add <data in base64>: copy a book over the cable, only into /sdcard/books.
int cmd_put(int argc, char **argv)
{
    std::string name, data;
    if (argc != 4 || !decode(argv[1], name) || !decode(argv[3], data) || name.empty() || name[0] == '.' ||
            name.find('/') != std::string::npos || name.find('\\') != std::string::npos || !plat::sd_mounted()) {
        std::puts("PUT error");
        return 1;
    }
    mkdir("/sdcard/books", 0775);
    FILE *f = std::fopen(("/sdcard/books/" + name).c_str(), std::strcmp(argv[2], "new") == 0 ? "wb" : "ab");
    const bool ok = f != nullptr && std::fwrite(data.data(), 1, data.size(), f) == data.size();
    if (f != nullptr) {
        std::fclose(f);
    }
    std::puts(ok ? "PUT ok" : "PUT error");
    return ok ? 0 : 1;
}

// shot: print the screen as run-length pairs (count, gray) in base64 lines "S:...", between
// "SHOT <w> <h>" and "SHOT END". tools/grab_shot.py turns it into a PNG.
int cmd_shot(int, char **)
{
    const uint8_t *px = plat::screen_mirror();
    if (px == nullptr) {
        std::puts("SHOT none");
        return 1;
    }
    std::printf("SHOT %d %d\n", plat::SCREEN_W, plat::SCREEN_H);
    const size_t total = static_cast<size_t>(plat::SCREEN_W) * plat::SCREEN_H;
    unsigned char raw[288];
    unsigned char text[400];
    size_t used = 0;
    auto out = [&](bool last) {
        if (used == 0 || (!last && used < sizeof(raw))) {
            return;
        }
        size_t len = 0;
        (void)mbedtls_base64_encode(text, sizeof(text), &len, raw, used);
        std::printf("S:%.*s\n", static_cast<int>(len), reinterpret_cast<const char *>(text));
        used = 0;
    };
    for (size_t i = 0; i < total;) {
        const uint8_t v = px[i];
        size_t n = 1;
        while (i + n < total && px[i + n] == v && n < 255) {
            ++n;
        }
        raw[used++] = static_cast<unsigned char>(n);
        raw[used++] = v;
        out(false);
        i += n;
    }
    out(true);
    std::puts("SHOT END");
    std::fflush(stdout);
    return 0;
}

void start_console()
{
    esp_console_repl_t *repl = nullptr;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "reader>";
    repl_config.max_cmdline_length = 1024;
    repl_config.task_stack_size = 6144;
    esp_console_dev_usb_serial_jtag_config_t dev = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    if (esp_console_new_repl_usb_serial_jtag(&dev, &repl_config, &repl) != ESP_OK) {
        ESP_LOGW(TAG, "console unavailable");
        return;
    }
    const esp_console_cmd_t commands[] = {
        {.command = "tap", .help = "Simulate a tap", .hint = nullptr, .func = cmd_tap},
        {.command = "key", .help = "Simulate a key", .hint = nullptr, .func = cmd_key},
        {.command = "ui", .help = "Print the texts on screen", .hint = nullptr, .func = cmd_ui},
        {.command = "put", .help = "Copy a book to the card", .hint = nullptr, .func = cmd_put},
        {.command = "stat", .help = "Memory, battery, card", .hint = nullptr, .func = cmd_stat},
        {.command = "mem", .help = "Tasks and internal RAM blocks >= 2 KB", .hint = nullptr, .func = cmd_mem},
        {.command = "shot", .help = "Print the screen (run-length, base64)", .hint = nullptr, .func = cmd_shot},
        {.command = "nosaved", .help = "Test: saved networks match nothing (on|off, RAM only)", .hint = nullptr,
         .func = cmd_nosaved},
        {.command = "bt", .help = "Bluetooth chip: ver, name, state, mode N, key K", .hint = nullptr, .func = cmd_bt},
    };
    for (const auto &command : commands) {
        (void)esp_console_cmd_register(&command);
    }
    (void)esp_console_start_repl(repl);
}
#endif // CONFIG_ESP_READER_CONSOLE

} // namespace

extern "C" void app_main(void)
{
    log_memory("boot");
    if (!plat::init()) {
        ESP_LOGE(TAG, "hardware init failed");
        return;
    }
    log_memory("hardware ready");
    ui::start(screens::make_home(), screens::shell());
    ui::redraw_full();
    log_memory("home ready");
#if CONFIG_ESP_READER_CONSOLE
    start_console();
#endif

    // LVGL and every screen run on this task (internal stack: it also writes NVS and enters light sleep).
    const uint32_t started = plat::millis();
    bool confirmed = false;
    while (true) {
        // A new app from Settings > Device > Update is kept once Home has run for 10 s (else a reset rolls back).
        if (!confirmed && plat::millis() - started > 10000) {
            plat::app_confirm();
            confirmed = true;
        }
        // Sleep until the next LVGL timer or screen tick is due (at most 20 ms, so keys stay quick), instead of
        // waking 200 times a second.
        const uint32_t wait_ms = std::clamp<uint32_t>(ui::loop_once(), 5, 20);
        plat::diag_poll();
#if CONFIG_ESP_READER_CONSOLE
        if (s_dump_ui.exchange(false)) {
            std::printf("UI: ");
            print_labels(lv_screen_active());
            print_labels(lv_layer_top());
            std::printf("\n");
        }
#endif
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}
