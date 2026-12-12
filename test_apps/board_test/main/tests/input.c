/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `input`: keys (`keys` device, board API) and FT6336U touch (`touch` device behind TouchIface).
 * Commands: `keys [seconds]`, `keys sleep|resume`, `touch [seconds]` (input_touch.cpp). Selftest `input`.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/input_keys.h"
#include "brookesia/hal_metalio/board/input_touch.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "bm_test.h"

#define KEYS_DEVICE   "keys"
#define TOUCH_DEVICE  "touch"
#define TCA_DEVICE    "io_expander"
#define USER_GPIO     (61)
#define TOUCH_ADDR    (0x38)
#define KEY_PINS_MASK (ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P10) | \
                       ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P11) | \
                       ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P17))

/* Defined in input_touch.cpp. */
void bm_test_input_register_touch(void);

/* `touch probe`: right after reset, before `selftest`/`epd` (which switch P05 on). Inits nothing but io_expander. */
int bm_test_input_touch_probe(void)
{
    void *tca = bm_test_get_device(TCA_DEVICE);
    if (tca == NULL) {
        bm_test_log("touch probe: io_expander unavailable");
        return 1;
    }
    esp_metalio_io_expander_state_t state = {0};
    const esp_err_t state_ret = esp_metalio_io_expander_get_state(tca, &state);
    const uint16_t p05 = ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P05);
    const esp_err_t probe = esp_metalio_i2c_bus_probe(TOUCH_ADDR, 50);
    bm_test_log("touch probe: 0x%02X -> %s, P05 %s out=%d (%s)", TOUCH_ADDR, esp_err_to_name(probe),
                (state.direction & p05) ? "IN " : "OUT", (state.output & p05) ? 1 : 0, esp_err_to_name(state_ret));
    return (probe == ESP_OK) ? 0 : 1;
}

int bm_test_input_parse_seconds(int argc, char **argv, int index)
{
    int seconds = 10;
    if (argc > index) {
        seconds = atoi(argv[index]);
    }
    return (seconds < 1) ? 1 : ((seconds > 300) ? 300 : seconds);
}

static void on_key(const esp_metalio_key_event_t *event, void *user_ctx)
{
    (void)user_ctx;
    bm_test_log("keys: %-7s %-5s hold=%lu ms", esp_metalio_keys_name(event->key),
                esp_metalio_keys_event_name(event->type), (unsigned long)event->hold_ms);
}

static void print_key_pins(void *tca)
{
    esp_metalio_io_expander_state_t state = {0};
    uint16_t levels = 0;
    const esp_err_t ret = esp_metalio_io_expander_get_state(tca, &state);
#if defined(ESP_METALIO_IO_EXPANDER_INT_ON_LINE)
    /* Newer core: cached levels, no read (a read would release the INT of the other subscribers). */
    const esp_err_t in_ret = esp_metalio_io_expander_get_cached_inputs(tca, &levels);
#else
    const esp_err_t in_ret = esp_metalio_io_expander_read_inputs(tca, &levels);
#endif
    static const struct {
        int pin;
        const char *name;
    } pins[] = {
        {ESP_METALIO_IO_EXPANDER_P10, "P10 VOL+"}, {ESP_METALIO_IO_EXPANDER_P11, "P11 VOL-"},
        {ESP_METALIO_IO_EXPANDER_P17, "P17 POWER"},
    };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); ++i) {
        const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(pins[i].pin);
        bm_test_log("keys: %-9s %s out=%d in=%d", pins[i].name, (state.direction & bit) ? "IN " : "OUT",
                    (state.output & bit) ? 1 : 0, (levels & bit) ? 1 : 0);
    }
    if ((ret != ESP_OK) || (in_ret != ESP_OK)) {
        bm_test_log("keys: TCA read %s / %s", esp_err_to_name(ret), esp_err_to_name(in_ret));
    }
}

static int cmd_keys(int argc, char **argv)
{
    void *tca = bm_test_get_device(TCA_DEVICE);
    if ((tca == NULL) || (bm_test_get_device(KEYS_DEVICE) == NULL)) {
        bm_test_log("keys: device unavailable");
        return 1;
    }
    if ((argc > 1) && (strcmp(argv[1], "sleep") == 0)) {
        const esp_err_t ret = esp_metalio_keys_prepare_sleep();
        bm_test_log("keys: prepare_sleep -> %s", esp_err_to_name(ret));
        print_key_pins(tca);
        return (ret == ESP_OK) ? 0 : 1;
    }
    if ((argc > 1) && (strcmp(argv[1], "resume") == 0)) {
        const esp_err_t ret = esp_metalio_keys_resume();
        bm_test_log("keys: resume -> %s", esp_err_to_name(ret));
        print_key_pins(tca);
        return (ret == ESP_OK) ? 0 : 1;
    }
    if ((argc > 1) && (strcmp(argv[1], "pins") == 0)) {
        print_key_pins(tca);
        bm_test_log("keys: USER GPIO%d level=%d idle=%d", USER_GPIO, gpio_get_level(USER_GPIO),
                    esp_metalio_keys_get_user_idle_level());
        return 0;
    }
    const int seconds = bm_test_input_parse_seconds(argc, argv, 1);
    esp_err_t ret = esp_metalio_keys_add_callback(on_key, NULL);
    if (ret != ESP_OK) {
        bm_test_log("keys: subscribe -> %s", esp_err_to_name(ret));
        return 1;
    }
    bm_test_log("keys: printing events for %d s (USER idle=%d). Press VOL+, VOL-, POWER, USER, short and long.",
                seconds, esp_metalio_keys_get_user_idle_level());
    vTaskDelay(pdMS_TO_TICKS(seconds * 1000));
    (void)esp_metalio_keys_remove_callback(on_key, NULL);
    bm_test_log("keys: done");
    return 0;
}

static esp_err_t input_selftest(void)
{
    esp_err_t result = ESP_OK;
    void *tca = bm_test_get_device(TCA_DEVICE);
    if (tca == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Keys: device up, TCA key pins are inputs, USER idle level learned. */
    if (bm_test_get_device(KEYS_DEVICE) == NULL) {
        bm_test_log("input: keys device FAIL");
        result = ESP_FAIL;
    } else {
        esp_metalio_io_expander_state_t state = {0};
        esp_err_t ret = esp_metalio_io_expander_get_state(tca, &state);
        const bool inputs = (ret == ESP_OK) && ((state.direction & KEY_PINS_MASK) == KEY_PINS_MASK);
        bm_test_log("input: keys ok, P10/P11/P17 inputs=%s, USER GPIO%d level=%d idle=%d", inputs ? "yes" : "NO",
                    USER_GPIO, gpio_get_level(USER_GPIO), esp_metalio_keys_get_user_idle_level());
        if (!inputs) {
            result = ESP_FAIL;
        }
        for (int key = 0; key < ESP_METALIO_KEY_NUM; ++key) {
            if (esp_metalio_keys_is_down((esp_metalio_key_t)key)) {
                bm_test_log("input: warning, %s reported down", esp_metalio_keys_name((esp_metalio_key_t)key));
            }
        }
    }
    /* Touch: probe before init (no reset yet), then init (pulses P12) and read the chip id / firmware. P05 may
     * already be on here (the core selftest acquires the panel): use `touch probe` right after reset for that. */
    (void)bm_test_input_touch_probe();
    if (bm_test_get_device(TOUCH_DEVICE) == NULL) {
        bm_test_log("input: touch device FAIL (no ACK at 0x38? is P05, the screen power, on? see `touch probe`)");
        return ESP_FAIL;
    }
    esp_metalio_touch_chip_info_t info = {0};
    const esp_err_t ret = esp_metalio_touch_read_chip_info(&info);
    bm_test_log("input: FT6336U chip=0x%02X%s fw=0x%02X vendor=0x%02X lib=0x%04X g_mode=%u -> %s", info.chip_id,
                (info.chip_id == 0x64) ? " (FT6336U)" : " (unexpected)", info.fw_ver, info.vendor_id, info.lib_ver,
                info.g_mode, esp_err_to_name(ret));
    if (ret != ESP_OK) {
        result = ESP_FAIL;
    }
    esp_metalio_touch_stats_t stats = {0};
    (void)esp_metalio_touch_get_stats(&stats);
    bm_test_log("input: touch INT GPIO5 level=%d (1 = not touched) samples=%lu errors=%lu", stats.int_level,
                (unsigned long)stats.samples, (unsigned long)stats.read_errors);
    return result;
}

void bm_test_register_input(void)
{
    const esp_console_cmd_t keys = {
        .command = "keys",
        .help = "keys [seconds]: print key events (default 10 s); keys pins|sleep|resume",
        .hint = NULL,
        .func = cmd_keys,
    };
    (void)bm_test_register_cmd(&keys);
    bm_test_input_register_touch();
    (void)bm_test_add_selftest("input", input_selftest);
}
