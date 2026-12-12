/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `light`: front light, motor P03, SC7A20H. Commands: fl, vib, accel, light. The BacklightIface part is in
 * light_backlight.cpp (C++).
 */
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/light.h"
#include "bm_test.h"

#define FL_DEVICE "frontlight"
#define VIB_DEVICE "vibrator"
#define ACCEL_DEVICE "accel"
#define TCA_DEVICE "io_expander"
#define ACCEL_MAX_SECONDS (120)

/* Defined in light_backlight.cpp. */
esp_err_t bm_test_light_backlight(int percent, int on);

static bool parse_uint(const char *text, unsigned long max, unsigned long *out)
{
    char *end = NULL;
    const unsigned long value = strtoul(text, &end, 10);
    if ((text[0] == '\0') || (text[0] == '-') || (end == text) || (*end != '\0') || (value > max)) {
        return false;
    }
    *out = value;
    return true;
}

static void fl_status(void)
{
    uint8_t brightness = 0;
    uint8_t warmth = 0;
    bool on = false;
    const esp_err_t ret = esp_metalio_frontlight_get(&brightness, &warmth, &on);
    bm_test_log("fl: brightness=%u warmth=%u on=%d (%s)", brightness, warmth, on, esp_err_to_name(ret));
}

static int cmd_fl(int argc, char **argv)
{
    if (bm_test_get_device(FL_DEVICE) == NULL) {
        bm_test_log("fl: frontlight unavailable (ledc_ctrl frontlight_cool/warm?)");
        return 1;
    }
    esp_err_t ret = ESP_OK;
    if (argc == 1) {
        fl_status();
        return 0;
    }
    unsigned long bright = 0;
    unsigned long warm = 0;
    if ((argc == 2) && ((strcmp(argv[1], "on") == 0) || (strcmp(argv[1], "off") == 0))) {
        ret = esp_metalio_frontlight_set_on(strcmp(argv[1], "on") == 0);
    } else if ((argc == 3) && (strcmp(argv[1], "iface") == 0) && parse_uint(argv[2], 100, &bright)) {
        ret = bm_test_light_backlight((int)bright, -1);
    } else if ((argc == 3) && (strcmp(argv[1], "iface") == 0) &&
               ((strcmp(argv[2], "on") == 0) || (strcmp(argv[2], "off") == 0))) {
        ret = bm_test_light_backlight(-1, strcmp(argv[2], "on") == 0);
    } else if ((argc == 3) && parse_uint(argv[1], 100, &bright) && parse_uint(argv[2], 100, &warm)) {
        ret = esp_metalio_frontlight_set((uint8_t)bright, (uint8_t)warm);
        if (ret == ESP_OK) {
            ret = esp_metalio_frontlight_set_on(true);
        }
    } else {
        bm_test_log("fl: usage: fl [<bright 0..100> <warm 0..100>] | fl on|off | fl iface <0..100>|on|off");
        return 1;
    }
    bm_test_log("fl: %s -> %s", argv[1], esp_err_to_name(ret));
    fl_status();
    return (ret == ESP_OK) ? 0 : 1;
}

static void discharge_task(void *arg)
{
    (void)arg;
    const int64_t start = esp_timer_get_time();
    esp_metalio_vibrator_discharge(NULL);
    bm_test_log("vib: discharge done in %lld ms", (long long)((esp_timer_get_time() - start) / 1000));
    vTaskDelete(NULL);
}

static int cmd_vib(int argc, char **argv)
{
    if (bm_test_get_device(VIB_DEVICE) == NULL) {
        bm_test_log("vib: vibrator unavailable");
        return 1;
    }
    unsigned long ms = 0;
    esp_err_t ret = ESP_ERR_INVALID_ARG;
    if ((argc == 2) && ((strcmp(argv[1], "on") == 0) || (strcmp(argv[1], "off") == 0))) {
        ret = esp_metalio_vibrator_set(strcmp(argv[1], "on") == 0);
    } else if ((argc == 2) && (strcmp(argv[1], "discharge") == 0)) {
        /* Same function the P14 cycle calls; own task so the console stays responsive. */
        ret = (xTaskCreate(discharge_task, "vib_dis", 3072, NULL, 5, NULL) == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
    } else if ((argc == 2) && parse_uint(argv[1], ESP_METALIO_VIBRATOR_MAX_PULSE_MS, &ms)) {
        ret = esp_metalio_vibrator_pulse((uint32_t)ms);
    } else {
        bm_test_log("vib: usage: vib <ms 0..%d> (0 = default 50 ms) | vib on|off | vib discharge",
                    ESP_METALIO_VIBRATOR_MAX_PULSE_MS);
        return 1;
    }
    bm_test_log("vib: %s -> %s", argv[1], esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static void motion_cb(uint8_t aoi1_src, void *user_ctx)
{
    (void)user_ctx;
    bm_test_log("accel: motion AOI1_SRC=0x%02X", aoi1_src);
}

static int accel_watch(unsigned long seconds)
{
    esp_err_t ret = esp_metalio_accel_set_sampling(true);
    if (ret != ESP_OK) {
        bm_test_log("accel: sampling on -> %s", esp_err_to_name(ret));
        return 1;
    }
    vTaskDelay(pdMS_TO_TICKS(100)); /* First samples after turn-on (100 Hz, HR) */
    const int64_t end = esp_timer_get_time() + (int64_t)seconds * 1000000LL;
    int fails = 0;
    do {
        int16_t x = 0;
        int16_t y = 0;
        int16_t z = 0;
        esp_metalio_accel_orient_t orient = ESP_METALIO_ACCEL_ORIENT_UNKNOWN;
        ret = esp_metalio_accel_get_orientation(&orient, &x, &y, &z);
        if (ret == ESP_OK) {
            bm_test_log("accel: x=%d y=%d z=%d mg orient=%s", x, y, z, esp_metalio_accel_orient_name(orient));
        } else {
            ++fails;
            bm_test_log("accel: read -> %s", esp_err_to_name(ret));
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    } while (esp_timer_get_time() < end);
    return (fails == 0) ? 0 : 1;
}

static int cmd_accel(int argc, char **argv)
{
    if (bm_test_get_device(ACCEL_DEVICE) == NULL) {
        bm_test_log("accel: SC7A20H unavailable");
        return 1;
    }
    unsigned long value = 0;
    esp_err_t ret = ESP_ERR_INVALID_ARG;
    if (argc == 1) {
        return accel_watch(5);
    }
    if ((argc == 2) && parse_uint(argv[1], ACCEL_MAX_SECONDS, &value)) {
        return accel_watch(value);
    }
    if ((argc >= 3) && (strcmp(argv[1], "int") == 0) && (strcmp(argv[2], "on") == 0)) {
        unsigned long threshold = 256;
        if ((argc == 4) && !parse_uint(argv[3], 2000, &threshold)) {
            bm_test_log("accel: threshold 0..2000 mg");
            return 1;
        }
        ret = esp_metalio_accel_enable_motion_int((uint16_t)threshold, motion_cb, NULL);
    } else if ((argc == 3) && (strcmp(argv[1], "int") == 0) && (strcmp(argv[2], "off") == 0)) {
        ret = esp_metalio_accel_disable_motion_int();
    } else if ((argc == 2) && (strcmp(argv[1], "release") == 0)) {
        ret = esp_metalio_accel_release_int_line();
    } else if ((argc == 2) && (strcmp(argv[1], "id") == 0)) {
        uint8_t addr = 0;
        uint8_t who = 0;
        ret = esp_metalio_accel_get_id(&addr, &who);
        bm_test_log("accel: addr=0x%02X WHO_AM_I=0x%02X", addr, who);
    } else {
        bm_test_log("accel: usage: accel [seconds 0..%d] | accel id | accel int on [mg] | accel int off | "
                    "accel release", ACCEL_MAX_SECONDS);
        return 1;
    }
    bm_test_log("accel: %s -> %s", argv[1], esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static int cmd_light(int argc, char **argv)
{
    esp_err_t ret = ESP_ERR_INVALID_ARG;
    if ((argc >= 2) && (strcmp(argv[1], "sleep") == 0) && (argc <= 3)) {
        const bool hold = (argc == 3) && (strcmp(argv[2], "hold") == 0);
        ret = esp_metalio_light_prepare_sleep(hold);
    } else if ((argc == 2) && (strcmp(argv[1], "resume") == 0)) {
        ret = esp_metalio_light_resume();
    } else {
        bm_test_log("light: usage: light sleep [hold] | light resume   (park GPIO6/7, P03, SC7A20H INT1)");
        return 1;
    }
    bm_test_log("light: %s -> %s", argv[1], esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static esp_err_t light_selftest(void)
{
    /* SC7A20H: probe, WHO_AM_I, one sample with a plausible gravity magnitude. */
    esp_err_t ret = (bm_test_get_device(ACCEL_DEVICE) != NULL) ? ESP_OK : ESP_ERR_NOT_FOUND;
    uint8_t addr = 0;
    uint8_t who = 0;
    if (ret == ESP_OK) {
        ret = esp_metalio_accel_get_id(&addr, &who);
        const bool known = (who == 0x11) || (who == 0x33) || (who == 0x32) || (who == 0x44);
        bm_test_log("light: SC7A20H @0x%02X WHO_AM_I=0x%02X known=%d", addr, who, known);
        if ((ret == ESP_OK) && !known) {
            ret = ESP_ERR_INVALID_RESPONSE;
        }
    }
    if (ret == ESP_OK) {
        ret = esp_metalio_accel_set_sampling(true);
        vTaskDelay(pdMS_TO_TICKS(100)); /* Several samples at 100 Hz before the first read */
    }
    if (ret == ESP_OK) {
        int16_t x = 0;
        int16_t y = 0;
        int16_t z = 0;
        ret = esp_metalio_accel_read_mg(&x, &y, &z);
        const long mag2 = (long)x * x + (long)y * y + (long)z * z;
        bm_test_log("light: accel x=%d y=%d z=%d mg (%s)", x, y, z, esp_err_to_name(ret));
        if ((ret == ESP_OK) && ((mag2 < 600L * 600L) || (mag2 > 1400L * 1400L))) {
            ret = ESP_ERR_INVALID_RESPONSE; /* |g| outside 0.6..1.4 g while at rest */
        }
    }
    /* Front light: low level on, then off, through the hal_metalio API and the standard BacklightIface. */
    esp_err_t fl_ret = (bm_test_get_device(FL_DEVICE) != NULL) ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (fl_ret == ESP_OK) {
        fl_ret = esp_metalio_frontlight_set(5, 50);
        if (fl_ret == ESP_OK) {
            fl_ret = esp_metalio_frontlight_set_on(true);
        }
        vTaskDelay(pdMS_TO_TICKS(300));
        const esp_err_t off = esp_metalio_frontlight_set(0, 50);
        fl_ret = (fl_ret == ESP_OK) ? off : fl_ret;
        bm_test_log("light: frontlight 5%% -> 0%%: %s", esp_err_to_name(fl_ret));
    }
    if (fl_ret == ESP_OK) {
        fl_ret = bm_test_light_backlight(0, 1);
    }
    /* Motor: device init leaves P03 output low (no vibration in the selftest). */
    esp_err_t vib_ret = ESP_ERR_NOT_FOUND;
    void *tca = bm_test_get_device(TCA_DEVICE);
    if ((tca != NULL) && (bm_test_get_device(VIB_DEVICE) != NULL)) {
        esp_metalio_io_expander_state_t state = {0};
        vib_ret = esp_metalio_io_expander_get_state(tca, &state);
        const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P03);
        const bool low_out = !(state.direction & bit) && !(state.output & bit);
        bm_test_log("light: P03 out-low=%d", low_out);
        if ((vib_ret == ESP_OK) && !low_out) {
            vib_ret = ESP_ERR_INVALID_STATE;
        }
    }
    if (ret == ESP_OK) {
        ret = fl_ret;
    }
    return (ret == ESP_OK) ? vib_ret : ret;
}

void bm_test_register_light(void)
{
    const esp_console_cmd_t cmds[] = {
        {
            .command = "fl",
            .help = "Front light: fl <bright 0..100> <warm 0..100> | fl on|off | fl iface <0..100>|on|off | fl",
            .hint = NULL,
            .func = cmd_fl,
        },
        {
            .command = "vib",
            .help = "Motor P03: vib <ms> | vib on|off | vib discharge (3 s, as the P14 BT reset)",
            .hint = NULL,
            .func = cmd_vib,
        },
        {
            .command = "accel",
            .help = "SC7A20H: accel [seconds] (xyz + orientation every 0.5 s) | id | int on [mg] | int off | release",
            .hint = NULL,
            .func = cmd_accel,
        },
        {
            .command = "light",
            .help = "light sleep [hold] | light resume",
            .hint = NULL,
            .func = cmd_light,
        },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); ++i) {
        (void)bm_test_register_cmd(&cmds[i]);
    }
    (void)bm_test_add_selftest("light", light_selftest);
}
