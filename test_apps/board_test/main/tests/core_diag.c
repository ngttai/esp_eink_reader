/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Diagnostic `tcastep`: talk to the TCA9555 over a private I2C bus, WITHOUT the io_expander device, and apply
 * the io_expander defaults one pin at a time with a log line and a pause before each change. Use it right after
 * reset (before any other command) to find a pin whose default turns the board off.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "soc/soc_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bm_test.h"

#define DIAG_SDA      (0)
#define DIAG_SCL      (1)
#define DIAG_ADDR     (0x20)
#define DIAG_OUT_MASK (0x1C3F) /* board_devices.yaml io_expander output_mask */
#define DIAG_LEVELS   (0x1420) /* board_devices.yaml io_expander output_levels (P05 = 1) */
#define REG_INPUT     (0x00)
#define REG_OUTPUT    (0x02)
#define REG_DIRECTION (0x06)

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(1000)); /* let USB-Serial/JTAG drain before the next pin change */
}

static esp_err_t rd16(uint8_t reg, uint16_t *v)
{
    uint8_t b[2] = {0};
    esp_err_t ret = i2c_master_transmit_receive(s_dev, &reg, 1, b, 2, 100);
    *v = (uint16_t)(b[0] | (b[1] << 8));
    return ret;
}

static esp_err_t wr16(uint8_t reg, uint16_t v)
{
    uint8_t b[3] = {reg, (uint8_t)(v & 0xff), (uint8_t)(v >> 8)};
    return i2c_master_transmit(s_dev, b, sizeof(b), 100);
}

static void diag_close(void)
{
    if (s_dev != NULL) {
        (void)i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    if (s_bus != NULL) {
        (void)i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }
}

static esp_err_t diag_open(void)
{
    /* A second controller on GPIO0/1 would steal the pins from the board manager's i2c_master: refuse once any
     * I2C bus exists (the board manager or an earlier command created it). */
    /* i2c_master_get_bus_handle() logs an error for every port not in use: silence it for the probe. */
    const esp_log_level_t level = esp_log_level_get("i2c.master");
    esp_log_level_set("i2c.master", ESP_LOG_NONE);
    bool busy = false;
#ifdef SOC_HP_I2C_NUM
    for (int port = 0; (port < SOC_HP_I2C_NUM) && !busy; ++port) {
#else
    for (int port = 0; (port < SOC_I2C_NUM) && !busy; ++port) {
#endif
        i2c_master_bus_handle_t existing = NULL;
        busy = (i2c_master_get_bus_handle((i2c_port_num_t)port, &existing) == ESP_OK);
    }
    esp_log_level_set("i2c.master", level);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = DIAG_SDA,
        .scl_io_num = DIAG_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (ret != ESP_OK) {
        return ret;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = DIAG_ADDR,
        .scl_speed_hz = 100000,
    };
    ret = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (ret != ESP_OK) {
        (void)i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }
    return ret;
}

static void dump(void)
{
    uint16_t in = 0, out = 0, dir = 0;
    esp_err_t a = rd16(REG_INPUT, &in);
    esp_err_t b = rd16(REG_OUTPUT, &out);
    esp_err_t c = rd16(REG_DIRECTION, &dir);
    say("tcastep: in=0x%04x out=0x%04x dir=0x%04x (1=input) (%s %s %s)", in, out, dir, esp_err_to_name(a),
        esp_err_to_name(b), esp_err_to_name(c));
}

static const char *pin_name(int bit, char buf[4])
{
    buf[0] = 'P';
    buf[1] = (char)('0' + (bit >> 3));
    buf[2] = (char)('0' + (bit & 7));
    buf[3] = '\0';
    return buf;
}

static int tcastep_body(int argc, char **argv);

static int cmd_tcastep(int argc, char **argv)
{
    const int ret = tcastep_body(argc, argv);
    diag_close();
    return ret;
}

static int tcastep_body(int argc, char **argv)
{
    esp_err_t ret = diag_open();
    if (ret != ESP_OK) {
        say("tcastep: private bus refused: %s (an I2C bus is already up: reset, then run tcastep first)", esp_err_to_name(ret));
        return 1;
    }
    dump();
    if ((argc < 2) || (strcmp(argv[1], "read") == 0)) {
        return 0;
    }
    if (strcmp(argv[1], "p05off") == 0) {
        /* `tcastep p05off <ms>`: P05 output 0 for <ms>, then back to 1. Self-restoring: if USB drops while P05 is
         * low, the monitor reconnects and the log shows whether the board kept running. */
        const int ms = (argc > 2) ? atoi(argv[2]) : 3000;
        uint16_t out = 0, dir = 0;
        if ((rd16(REG_OUTPUT, &out) != ESP_OK) || (rd16(REG_DIRECTION, &dir) != ESP_OK) || (dir & 0x0020)) {
            say("tcastep: P05 is not an output yet (run `tcastep run 0 0x1420` first)");
            return 1;
        }
        say("tcastep: P05 -> 0 for %d ms", ms);
        (void)wr16(REG_OUTPUT, (uint16_t)(out & ~0x0020));
        vTaskDelay(pdMS_TO_TICKS(ms));
        ret = wr16(REG_OUTPUT, (uint16_t)(out | 0x0020));
        for (int i = 0; i < 20; ++i) {
            say("tcastep: P05 back to 1 (%s), board kept running, %d", esp_err_to_name(ret), i);
        }
        dump();
        return 0;
    }
    /* `tcastep run [skip_mask] [levels]`: same order as io_expander init (latch, then direction pin by pin). */
    const uint16_t skip = (argc > 2) ? (uint16_t)strtoul(argv[2], NULL, 0) : 0;
    const uint16_t levels = (argc > 3) ? (uint16_t)strtoul(argv[3], NULL, 0) : DIAG_LEVELS;
    uint16_t out = 0, dir = 0;
    if ((rd16(REG_OUTPUT, &out) != ESP_OK) || (rd16(REG_DIRECTION, &dir) != ESP_OK)) {
        say("tcastep: read failed");
        return 1;
    }
    const uint16_t mask = DIAG_OUT_MASK & (uint16_t)~skip;
    const uint16_t new_out = (uint16_t)((out & ~mask) | (levels & mask));
    say("tcastep: latch out 0x%04x -> 0x%04x (inputs stay inputs, no pin moves yet)", out, new_out);
    if (wr16(REG_OUTPUT, new_out) != ESP_OK) {
        say("tcastep: latch write failed");
        return 1;
    }
    dump();
    char nb[4];
    for (int bit = 0; bit < 16; ++bit) {
        const uint16_t m = (uint16_t)(1u << bit);
        if (!(mask & m) || !(dir & m)) {
            continue;
        }
        say("tcastep: NEXT %s -> output %d ...", pin_name(bit, nb), (new_out & m) ? 1 : 0);
        dir = (uint16_t)(dir & ~m);
        ret = wr16(REG_DIRECTION, dir);
        say("tcastep: %s done (%s), still alive", nb, esp_err_to_name(ret));
    }
    dump();
    for (int i = 10; i > 0; --i) {
        say("tcastep: all applied, alive, %d s", i);
    }
    say("tcastep: done, board alive. Reset before other tests.");
    return 0;
}

void bm_test_register_core_diag(void)
{
    const esp_console_cmd_t cmd = {
        .command = "tcastep",
        .help = "Diagnostic, right after reset only: tcastep [read] | p05off <ms> | run [skip_mask] [levels]: apply io_expander defaults pin "
        "by pin with a pause, private I2C bus",
        .hint = NULL,
        .func = cmd_tcastep,
    };
    (void)bm_test_register_cmd(&cmd);
}
