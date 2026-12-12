/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "brookesia/hal_adaptor/board_manager.h"
#include "bm_test.h"

static const char *TAG = "bm_test";

#define MAX_SELFTESTS (16)

typedef struct {
    const char *feature;
    bm_test_selftest_fn_t fn;
} selftest_t;

static selftest_t s_selftests[MAX_SELFTESTS];
static int s_selftest_count;

void bm_test_log(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    printf("[BMT] ");
    vprintf(fmt, args);
    printf("\n");
    va_end(args);
}

esp_err_t bm_test_register_cmd(const esp_console_cmd_t *cmd)
{
    const esp_err_t ret = esp_console_cmd_register(cmd);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Register command %s failed: %s", cmd ? cmd->command : "(null)", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t bm_test_add_selftest(const char *feature, bm_test_selftest_fn_t fn)
{
    if ((feature == NULL) || (fn == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_selftest_count >= MAX_SELFTESTS) {
        return ESP_ERR_NO_MEM;
    }
    s_selftests[s_selftest_count++] = (selftest_t) {
        .feature = feature, .fn = fn
    };
    return ESP_OK;
}

#define MAX_DEVICES (16)

typedef struct {
    const char *name;
    void *handle;
} device_entry_t;

/* Devices this app initialized (one reference each, kept). Avoids querying the handle of a device that is not
 * initialized yet, which makes Board Manager log an error. Console commands run on one task. */
static device_entry_t s_devices[MAX_DEVICES];

void *bm_test_get_device(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    int free_slot = -1;
    for (int i = 0; i < MAX_DEVICES; ++i) {
        if ((s_devices[i].name != NULL) && (strcmp(s_devices[i].name, name) == 0)) {
            return s_devices[i].handle;
        }
        if ((s_devices[i].name == NULL) && (free_slot < 0)) {
            free_slot = i;
        }
    }
    void *handle = NULL;
    esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(name);
    if (ret == ESP_OK) {
        ret = brookesia_hal_board_manager_get_device_handle(name, &handle);
    }
    if ((ret != ESP_OK) || (handle == NULL)) {
        ESP_LOGE(TAG, "Device %s unavailable: %s", name, esp_err_to_name(ret));
        return NULL;
    }
    if (free_slot >= 0) {
        s_devices[free_slot] = (device_entry_t) {
            .name = name, .handle = handle
        };
    }
    return handle;
}

int bm_test_parse_tca_pin(const char *text)
{
    if (text == NULL) {
        return -1;
    }
    if (((text[0] == 'P') || (text[0] == 'p')) && isdigit((unsigned char)text[1]) &&
            isdigit((unsigned char)text[2]) && (text[3] == '\0')) {
        const int port = text[1] - '0';
        const int bit = text[2] - '0';
        return ((port <= 1) && (bit <= 7)) ? (port * 8 + bit) : -1;
    }
    char *end = NULL;
    const long pin = strtol(text, &end, 10);
    return ((end != text) && (*end == '\0') && (pin >= 0) && (pin <= 15)) ? (int)pin : -1;
}

static int cmd_selftest(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    int passed = 0;
    int failed = 0;
    for (int i = 0; i < s_selftest_count; ++i) {
        const int64_t start = esp_timer_get_time();
        bm_test_log("SELFTEST %s: start", s_selftests[i].feature);
        const esp_err_t ret = s_selftests[i].fn();
        const long long ms = (long long)((esp_timer_get_time() - start) / 1000);
        if (ret == ESP_OK) {
            ++passed;
            bm_test_log("SELFTEST %s: PASS (%lld ms)", s_selftests[i].feature, ms);
        } else {
            ++failed;
            bm_test_log("SELFTEST %s: FAIL %s (%lld ms)", s_selftests[i].feature, esp_err_to_name(ret), ms);
        }
    }
    bm_test_log("SELFTEST RESULT: %d pass, %d fail", passed, failed);
    return (failed == 0) ? 0 : 1;
}

static void register_selftest_cmd(void)
{
    const esp_console_cmd_t cmd = {
        .command = "selftest",
        .help = "Run every registered feature selftest (no manual action)",
        .hint = NULL,
        .func = cmd_selftest,
    };
    (void)bm_test_register_cmd(&cmd);
}

void app_main(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "bmt>";
    repl_config.max_cmdline_length = 256;
    esp_console_dev_usb_serial_jtag_config_t dev_config = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&dev_config, &repl_config, &repl));
    ESP_ERROR_CHECK(esp_console_register_help_command());

    register_selftest_cmd();
    bm_test_register_core();
    bm_test_register_input();
    bm_test_register_power();
    bm_test_register_storage();
    bm_test_register_audio();
    bm_test_register_light();

    bm_test_log("Metalio board test ready: %d selftest(s). Type 'help'.", s_selftest_count);
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
