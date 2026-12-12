/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Core: shared I2C1 bus and TCA9555 (`io_expander`). Commands: i2cscan, tca. The epd command is in
 * core_epd.cpp (PanelIface is C++).
 */
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "bm_test.h"

#define TCA_DEVICE "io_expander"
#define TCA_PROTECTED_MASK (0x0807) /* P00..P02 (TPS65185) and P13 (power-off pulse) need -f */

/* Defined in core_diag.c. */
void bm_test_register_core_diag(void);
/* Defined in core_epd.cpp. */
void bm_test_core_register_epd(void);
esp_err_t bm_test_core_epd_selftest(void);

typedef struct {
    uint8_t addr;
    const char *name;
} known_device_t;

static const known_device_t k_known[] = {
    {0x19, "SC7A20H accel"}, {0x18, "SC7A20H accel (alt)"}, {0x20, "TCA9555 IO expander"},
    {0x38, "FT6336U touch"}, {0x3C, "camera"}, {0x51, "PCF8563 RTC"}, {0x55, "BQ27220 fuel gauge"},
    {0x68, "TPS65185 EPD PMIC (awake only)"}, {0x6B, "charger"},
};

static const char *known_name(uint8_t addr)
{
    for (size_t i = 0; i < sizeof(k_known) / sizeof(k_known[0]); ++i) {
        if (k_known[i].addr == addr) {
            return k_known[i].name;
        }
    }
    return "?";
}

static void pin_name(int pin, char out[4])
{
    out[0] = 'P';
    out[1] = (char)('0' + ((pin >> 3) & 1));
    out[2] = (char)('0' + (pin & 7));
    out[3] = '\0';
}

static int cmd_i2cscan(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (bm_test_get_device(TCA_DEVICE) == NULL) {
        bm_test_log("i2cscan: bus unavailable (io_expander init failed)");
        return 1;
    }
    /* Probe only: register reads at every ACK address can hang BQ27220. */
    int found = 0;
    for (uint8_t addr = 0x08; addr < 0x78; ++addr) {
        if (esp_metalio_i2c_bus_probe(addr, 50) == ESP_OK) {
            bm_test_log("i2cscan: 0x%02X %s", addr, known_name(addr));
            ++found;
        }
    }
    bm_test_log("i2cscan: %d device(s)", found);
    return 0;
}

static void tca_dump(void *tca)
{
    esp_metalio_io_expander_state_t state = {0};
    uint16_t inputs = 0;
    const esp_err_t state_ret = esp_metalio_io_expander_get_state(tca, &state);
    const esp_err_t in_ret = esp_metalio_io_expander_read_inputs(tca, &inputs);
    if ((state_ret != ESP_OK) || (in_ret != ESP_OK)) {
        bm_test_log("tca: read failed (%s / %s)", esp_err_to_name(state_ret), esp_err_to_name(in_ret));
        return;
    }
    bm_test_log("tca: addr=0x%02X in=0x%04X out=0x%04X dir=0x%04X (1=in) out_valid=%d INT GPIO%d",
                state.i2c_addr, inputs, state.output, state.direction, state.output_valid, (int)state.int_gpio_num);
    for (int pin = 0; pin < ESP_METALIO_IO_EXPANDER_PIN_NUM; ++pin) {
        char name[4];
        pin_name(pin, name);
        const bool is_input = (state.direction >> pin) & 1;
        bm_test_log("tca: %s %s in=%d out=%d", name, is_input ? "IN " : "OUT", (inputs >> pin) & 1,
                    (state.output >> pin) & 1);
    }
}

static int cmd_tca(int argc, char **argv)
{
    void *tca = bm_test_get_device(TCA_DEVICE);
    if (tca == NULL) {
        bm_test_log("tca: io_expander unavailable");
        return 1;
    }
    if ((argc == 1) || (strcmp(argv[1], "dump") == 0)) {
        tca_dump(tca);
        return 0;
    }
    const bool force = (strcmp(argv[argc - 1], "-f") == 0);
    const int nargs = force ? argc - 1 : argc;
    const int pin = (nargs >= 3) ? bm_test_parse_tca_pin(argv[2]) : -1;
    if (pin < 0) {
        bm_test_log("tca: usage: tca [dump] | get <pin> | set <pin> <0|1> [-f] | dir <pin> <in|out> [-f]");
        return 1;
    }
    char name[4];
    pin_name(pin, name);
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(pin);
    if (strcmp(argv[1], "get") == 0) {
        bool level = false;
        const esp_err_t ret = esp_metalio_io_expander_get_level(tca, (uint8_t)pin, &level);
        bm_test_log("tca: get %s = %d (%s)", name, level, esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (nargs != 4) {
        bm_test_log("tca: missing value");
        return 1;
    }
    if ((bit & TCA_PROTECTED_MASK) && !force) {
        bm_test_log("tca: %s is protected (TPS65185 control or power-off pulse); add -f", name);
        return 1;
    }
    esp_err_t ret = ESP_ERR_INVALID_ARG;
    if (strcmp(argv[1], "set") == 0) {
        esp_metalio_io_expander_state_t state = {0};
        if ((esp_metalio_io_expander_get_state(tca, &state) == ESP_OK) && (state.direction & bit)) {
            bm_test_log("tca: note %s is an input; the latch is stored but not driven", name);
        }
        ret = esp_metalio_io_expander_set_level(tca, (uint8_t)pin, strcmp(argv[3], "0") != 0);
    } else if (strcmp(argv[1], "dir") == 0) {
        const bool input = (strcmp(argv[3], "in") == 0);
        if (!input && (strcmp(argv[3], "out") != 0)) {
            bm_test_log("tca: direction must be in or out");
            return 1;
        }
        ret = esp_metalio_io_expander_set_direction(tca, bit, input ? bit : 0);
    }
    bm_test_log("tca: %s %s %s -> %s", argv[1], name, argv[3], esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static void tcaint_cb(uint16_t levels, uint16_t changed, void *user_ctx)
{
    (void)user_ctx;
    bm_test_log("tcaint: levels=0x%04X changed=0x%04X", levels, changed);
}

static int cmd_tcaint(int argc, char **argv)
{
    void *tca = bm_test_get_device(TCA_DEVICE);
    if ((tca == NULL) || (argc != 2)) {
        bm_test_log("tcaint: usage: tcaint on|off");
        return 1;
    }
    const bool on = (strcmp(argv[1], "on") == 0);
    const esp_err_t ret = on ? esp_metalio_io_expander_add_int_callback(tca, tcaint_cb, NULL) :
                          esp_metalio_io_expander_remove_int_callback(tca, tcaint_cb, NULL);
    bm_test_log("tcaint: %s -> %s", argv[1], esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static void rail_cycle_task(void *arg)
{
    (void)arg;
    const int64_t start = esp_timer_get_time();
    const esp_err_t ret = esp_metalio_power_rail_cycle(ESP_METALIO_POWER_RAIL_P14,
                          ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS, ESP_METALIO_DISCHARGE_NONE, NULL);
    bm_test_log("rail: async cycle -> %s in %lld ms", esp_err_to_name(ret),
                (long long)((esp_timer_get_time() - start) / 1000));
    vTaskDelete(NULL);
}

static int cmd_rail(int argc, char **argv)
{
    if ((argc == 3) && (strcmp(argv[1], "cycle") == 0) && (strcmp(argv[2], "async") == 0)) {
        /* Runs in its own task so `epd gray` can be typed while the cycle blocks refreshes. */
        if (bm_test_get_device(TCA_DEVICE) == NULL) {
            return 1;
        }
        const bool ok = xTaskCreate(rail_cycle_task, "rail_cycle", 4096, NULL, 5, NULL) == pdPASS;
        bm_test_log("rail: async cycle %s", ok ? "started" : "task create failed");
        return ok ? 0 : 1;
    }
    if ((bm_test_get_device(TCA_DEVICE) == NULL) || (argc != 2)) {
        bm_test_log("rail: usage: rail acquire|release|dropboot|cycle [async]|discharge|status   (P14: BT + amplifier; no 4G fitted)");
        return 1;
    }
    esp_err_t ret = ESP_ERR_INVALID_ARG;
    if (strcmp(argv[1], "acquire") == 0) {
        ret = esp_metalio_power_rail_acquire(ESP_METALIO_POWER_RAIL_P14);
    } else if (strcmp(argv[1], "release") == 0) {
        ret = esp_metalio_power_rail_release(ESP_METALIO_POWER_RAIL_P14);
    } else if (strcmp(argv[1], "dropboot") == 0) {
        ret = esp_metalio_power_rail_drop_boot_ref(ESP_METALIO_POWER_RAIL_P14);
    } else if (strcmp(argv[1], "cycle") == 0) {
        /* No motor discharge; `rail discharge` uses the default one registered by the light feature. */
        ret = esp_metalio_power_rail_cycle(ESP_METALIO_POWER_RAIL_P14, ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS,
                                           ESP_METALIO_DISCHARGE_NONE, NULL);
    } else if (strcmp(argv[1], "discharge") == 0) {
        ret = esp_metalio_power_rail_cycle(ESP_METALIO_POWER_RAIL_P14, ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS, NULL, NULL);
    } else if (strcmp(argv[1], "status") == 0) {
        ret = ESP_OK;
    }
    uint32_t refs = 0;
    (void)esp_metalio_power_rail_get_refs(ESP_METALIO_POWER_RAIL_P14, &refs);
    bm_test_log("rail: %s -> %s, P14 refs=%u", argv[1], esp_err_to_name(ret), (unsigned)refs);
    return (ret == ESP_OK) ? 0 : 1;
}

static int cmd_sharedreset(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (bm_test_get_device(TCA_DEVICE) == NULL) {
        return 1;
    }
    const esp_err_t ret = esp_metalio_board_pulse_shared_reset();
    bm_test_log("sharedreset: P12 pulse -> %s (resets touch; no 4G/camera fitted)", esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static esp_err_t core_selftest(void)
{
    void *tca = bm_test_get_device(TCA_DEVICE);
    if (tca == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_metalio_io_expander_state_t state = {0};
    esp_err_t ret = esp_metalio_io_expander_get_state(tca, &state);
    if (ret == ESP_OK) {
        ret = esp_metalio_i2c_bus_probe(state.i2c_addr, 50);
        bm_test_log("core: probe TCA 0x%02X -> %s", state.i2c_addr, esp_err_to_name(ret));
    }
    uint16_t inputs = 0;
    if (ret == ESP_OK) {
        ret = esp_metalio_io_expander_read_inputs(tca, &inputs);
        bm_test_log("core: inputs 0x%04X -> %s", inputs, esp_err_to_name(ret));
    }
    if (ret == ESP_OK) {
        (void)esp_metalio_io_expander_get_state(tca, &state);
        const uint16_t p12 = ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P12);
        const uint16_t p13 = ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P13);
        const bool p12_ok = !(state.direction & p12) && (state.output & p12) && (inputs & p12);
        const bool p13_ok = !(state.direction & p13) && !(state.output & p13) && !(inputs & p13);
        bm_test_log("core: P12 out-high=%d P13 out-low=%d", p12_ok, p13_ok);
        if (!p12_ok || !p13_ok) {
            ret = ESP_ERR_INVALID_STATE;
        }
    }
    if (ret == ESP_OK) {
        ret = bm_test_core_epd_selftest();
    }
    return ret;
}

void bm_test_register_core(void)
{
    const esp_console_cmd_t i2cscan = {
        .command = "i2cscan",
        .help = "Probe every 7-bit address on the shared I2C1 bus (address phase only)",
        .hint = NULL,
        .func = cmd_i2cscan,
    };
    const esp_console_cmd_t tca = {
        .command = "tca",
        .help = "TCA9555: tca [dump] | get <pin> | set <pin> <0|1> [-f] | dir <pin> <in|out> [-f]; "
        "pin = P00..P17 or 0..15; P00-P02, P13 need -f",
        .hint = NULL,
        .func = cmd_tca,
    };
    const esp_console_cmd_t tcaint = {
        .command = "tcaint",
        .help = "Print TCA INT events (levels, changed): tcaint on|off",
        .hint = NULL,
        .func = cmd_tcaint,
    };
    const esp_console_cmd_t rail = {
        .command = "rail",
        .help = "Shared P14 rail (BT + amplifier) refcount: rail acquire|release|dropboot|cycle [async]|discharge|status",
        .hint = NULL,
        .func = cmd_rail,
    };
    const esp_console_cmd_t sharedreset = {
        .command = "sharedreset",
        .help = "Pulse the shared reset P12 (touch)",
        .hint = NULL,
        .func = cmd_sharedreset,
    };
    (void)bm_test_register_cmd(&i2cscan);
    (void)bm_test_register_cmd(&tca);
    (void)bm_test_register_cmd(&tcaint);
    (void)bm_test_register_cmd(&rail);
    (void)bm_test_register_cmd(&sharedreset);
    bm_test_core_register_epd();
    bm_test_register_core_diag();
    (void)bm_test_add_selftest("core", core_selftest);
}
