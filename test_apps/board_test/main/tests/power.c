/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `power` (branch task/bm-power): battery (BatteryIface + BQ27220 extras), charger, PCF8563 RTC,
 * light/deep sleep, power-off. Commands: bat, rtc, sleep, poweroff. Deep sleep and power-off ask for confirmation:
 * repeat the same command with `yes` within 20 s.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/power_battery_guard.h"
#include "brookesia/hal_metalio/board/power.h"
#include "brookesia/hal_metalio/board/power_charger.h"
#include "brookesia/hal_metalio/board/power_fuel_gauge.h"
#include "brookesia/hal_metalio/board/power_rtc.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "bm_test.h"

/* Defined in power_battery.cpp (BatteryIface is C++). */
esp_err_t bm_test_power_battery_print(void);

#define CONFIRM_WINDOW_US (20 * 1000 * 1000LL)
#define LIGHT_RTC_FALLBACK_S (30) /* ESP timer fallback when testing the RTC wake-up */

static char s_confirm_cmd[64];
static int64_t s_confirm_deadline_us;
static volatile uint32_t s_rtc_events;
static volatile uint32_t s_rtc_last_flags;
static uint32_t s_last_wake_causes;
static esp_err_t s_last_wake_err = ESP_ERR_NOT_FOUND;
static int64_t s_last_wake_slept_ms;

static void *get_tca(void)
{
    return bm_test_get_device("io_expander");
}

/* Two-step confirmation: the first call prints the prompt; the same command followed by `yes` runs it. */
static bool confirmed(int argc, char **argv)
{
    char cmd[sizeof(s_confirm_cmd)] = {0};
    const bool has_yes = (argc > 1) && (strcmp(argv[argc - 1], "yes") == 0);
    const int words = has_yes ? argc - 1 : argc;
    size_t len = 0;
    for (int i = 0; i < words; ++i) {
        const int n = snprintf(cmd + len, sizeof(cmd) - len, "%s%s", (i > 0) ? " " : "", argv[i]);
        if ((n < 0) || ((size_t)n >= sizeof(cmd) - len)) {
            break;
        }
        len += (size_t)n;
    }
    const int64_t now = esp_timer_get_time();
    if (has_yes && (strcmp(cmd, s_confirm_cmd) == 0) && (now < s_confirm_deadline_us)) {
        s_confirm_cmd[0] = '\0';
        return true;
    }
    if (has_yes) {
        /* A `yes` that matches no prompt never becomes a prompt itself. */
        bm_test_log("confirm: no matching prompt (or it expired): run `%s` first", cmd);
        return false;
    }
    strlcpy(s_confirm_cmd, cmd, sizeof(s_confirm_cmd));
    s_confirm_deadline_us = now + CONFIRM_WINDOW_US;
    bm_test_log("confirm: type `%s yes` within 20 s to run it", cmd);
    return false;
}

static void print_gauge_extras(void)
{
    void *gauge = bm_test_get_device("fuel_gauge");
    if (gauge == NULL) {
        bm_test_log("bat: fuel_gauge unavailable");
        return;
    }
    esp_metalio_fuel_gauge_snapshot_t s = {0};
    const esp_err_t ret = esp_metalio_fuel_gauge_read(gauge, &s);
    if (ret != ESP_OK) {
        bm_test_log("bat: gauge read failed: %s", esp_err_to_name(ret));
        return;
    }
    bm_test_log("bat: gauge V=%u mV I=%d mA Iavg=%d mA T=%d.%d C SOC(raw)=%u %% SOH=%u %% RC=%u FCC=%u DC=%u mAh "
                "cycles=%u TTE=%u TTF=%u min", s.voltage_mv, s.current_ma, s.avg_current_ma, s.temperature_dc / 10,
                abs(s.temperature_dc % 10), s.soc_pct, s.soh_pct, s.remaining_mah, s.full_charge_mah, s.design_mah,
                s.cycle_count, s.time_to_empty_min, s.time_to_full_min);
    bm_test_log("bat: gauge BS=0x%04X (present=%d DSG=%d FC=%d) OS=0x%04X (CFGUPDATE=%d SEC=%u) curve=%u %%",
                s.battery_status, s.present, s.discharging, s.full_charge, s.operation_status, s.cfg_update,
                s.security, esp_metalio_battery_percent_from_mv(s.voltage_mv, s.current_ma > 5));
}

static void print_charger(void)
{
    void *charger = bm_test_get_device("charger");
    if (charger == NULL) {
        bm_test_log("bat: charger unavailable");
        return;
    }
    esp_metalio_charger_status_t st = {0};
    const esp_err_t ret = esp_metalio_charger_get_status(charger, &st);
    if (ret != ESP_OK) {
        bm_test_log("bat: charger read failed: %s", esp_err_to_name(ret));
        return;
    }
    bm_test_log("bat: charger PART=0x%02X STATUS1=0x%02X CHG=%u (%s) VBUS=%u (%s) EN_CHG=%d HIZ=%d VREG=%lu mV "
                "ICHG=%lu mA ITERM=%lu mA", st.part_info, st.status1, st.chg_stat,
                esp_metalio_charger_stat_str(st.chg_stat), st.vbus_stat, esp_metalio_charger_vbus_str(st.vbus_stat),
                st.charge_enabled, st.hiz, (unsigned long)st.vreg_mv, (unsigned long)st.ichg_ma,
                (unsigned long)st.iterm_ma);
    /* The stock firmware sets VREG = 4400 mV at every boot (cx25601n.cc): LiHV cell, 100 % shown from 4300 mV.
     * This firmware only reads it. */
    if (st.vreg_mv > 4400) {
        bm_test_log("bat: WARNING VREG %lu mV above the stock 4400 mV (LiHV cell); this firmware never writes it",
                    (unsigned long)st.vreg_mv);
    } else if (st.vreg_mv != 4400) {
        bm_test_log("bat: note: VREG %lu mV differs from the stock 4400 mV (this firmware never writes it)",
                    (unsigned long)st.vreg_mv);
    }
}

static int cmd_bat(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const esp_err_t ret = bm_test_power_battery_print();
    print_gauge_extras();
    print_charger();
    return (ret == ESP_OK) ? 0 : 1;
}

static void rtc_event_cb(uint32_t flags, void *user_ctx)
{
    (void)user_ctx;
    s_rtc_last_flags = flags;
    s_rtc_events = s_rtc_events + 1;
    bm_test_log("rtc: INT on P16, flags=0x%02" PRIx32 "%s%s", flags,
                ((flags & ESP_METALIO_RTC_FLAG_ALARM) != 0) ? " ALARM" : "",
                ((flags & ESP_METALIO_RTC_FLAG_TIMER) != 0) ? " TIMER" : "");
}

static void *get_rtc(void)
{
    static bool cb_set;
    void *rtc = bm_test_get_device("rtc");
    if ((rtc != NULL) && !cb_set) {
        cb_set = (esp_metalio_rtc_set_callback(rtc, rtc_event_cb, NULL) == ESP_OK);
    }
    return rtc;
}

static void print_time(void *rtc)
{
    struct tm t = {0};
    bool valid = false;
    uint32_t flags = 0;
    esp_err_t ret = esp_metalio_rtc_get_time(rtc, &t, &valid);
    if (ret != ESP_OK) {
        bm_test_log("rtc: read failed: %s", esp_err_to_name(ret));
        return;
    }
    (void)esp_metalio_rtc_get_flags(rtc, &flags);
    bm_test_log("rtc: %04d-%02d-%02d %02d:%02d:%02d wday=%d valid=%d flags=0x%02" PRIx32 " events=%" PRIu32,
                t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, t.tm_wday, valid, flags,
                s_rtc_events);
}

static int cmd_rtc(int argc, char **argv)
{
    void *rtc = get_rtc();
    if (rtc == NULL) {
        bm_test_log("rtc: device unavailable");
        return 1;
    }
    const char *sub = (argc > 1) ? argv[1] : "get";
    if (strcmp(sub, "get") == 0) {
        print_time(rtc);
        return 0;
    }
    if ((strcmp(sub, "set") == 0) && (argc >= 4)) {
        struct tm t = {0};
        if ((sscanf(argv[2], "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday) != 3) ||
                (sscanf(argv[3], "%d:%d:%d", &t.tm_hour, &t.tm_min, &t.tm_sec) != 3)) {
            bm_test_log("rtc: usage rtc set YYYY-MM-DD HH:MM:SS");
            return 1;
        }
        t.tm_year -= 1900;
        t.tm_mon -= 1;
        struct tm norm = t;
        (void)mktime(&norm); /* computes tm_wday */
        t.tm_wday = norm.tm_wday;
        const esp_err_t ret = esp_metalio_rtc_set_time(rtc, &t);
        bm_test_log("rtc: set -> %s", esp_err_to_name(ret));
        print_time(rtc);
        return (ret == ESP_OK) ? 0 : 1;
    }
    if ((strcmp(sub, "alarm") == 0) && (argc >= 3)) {
        const uint32_t seconds = (uint32_t)strtoul(argv[2], NULL, 10);
        const esp_err_t ret = esp_metalio_rtc_start_timer(rtc, seconds);
        bm_test_log("rtc: timer %" PRIu32 " s -> %s (INT on P16 when it expires%s)", seconds, esp_err_to_name(ret),
                    (seconds > 255) ? ", rounded up to minutes" : "");
        return (ret == ESP_OK) ? 0 : 1;
    }
    if ((strcmp(sub, "alarmat") == 0) && (argc >= 3)) {
        struct tm t = {0};
        bool valid = false;
        esp_err_t ret = esp_metalio_rtc_get_time(rtc, &t, &valid);
        if ((ret == ESP_OK) && (sscanf(argv[2], "%d:%d", &t.tm_hour, &t.tm_min) != 2)) {
            ret = ESP_ERR_INVALID_ARG;
        }
        if (ret == ESP_OK) {
            ret = esp_metalio_rtc_set_alarm(rtc, &t);
        }
        bm_test_log("rtc: alarm today %02d:%02d -> %s", t.tm_hour, t.tm_min, esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(sub, "cancel") == 0) {
        const esp_err_t ret = esp_metalio_rtc_cancel(rtc);
        bm_test_log("rtc: cancel -> %s", esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    bm_test_log("rtc: usage rtc get | set YYYY-MM-DD HH:MM:SS | alarm <s> | alarmat HH:MM | cancel");
    return 1;
}

static void print_wake(void)
{
    static const struct {
        esp_sleep_source_t source;
        const char *name;
    } names[] = {
        {ESP_SLEEP_WAKEUP_EXT0, "EXT0"}, {ESP_SLEEP_WAKEUP_EXT1, "EXT1"}, {ESP_SLEEP_WAKEUP_TIMER, "TIMER"},
        {ESP_SLEEP_WAKEUP_GPIO, "GPIO"}, {ESP_SLEEP_WAKEUP_UART, "UART"},
    };
    char text[64] = "";
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if ((s_last_wake_causes & (1UL << names[i].source)) != 0) {
            strlcat(text, " ", sizeof(text));
            strlcat(text, names[i].name, sizeof(text));
        }
    }
    bm_test_log("sleep: last light sleep -> %s, slept %lld ms, causes 0x%08" PRIx32 "%s, rtc events=%" PRIu32,
                esp_err_to_name(s_last_wake_err), (long long)s_last_wake_slept_ms, s_last_wake_causes, text,
                s_rtc_events);
}

static int sleep_light(int argc, char **argv)
{
    esp_metalio_power_sleep_config_t cfg = ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT();
    void *rtc = NULL;
    uint32_t rtc_s = 0;
    if ((argc >= 4) && (strcmp(argv[2], "rtc") == 0)) {
        rtc_s = (uint32_t)strtoul(argv[3], NULL, 10);
        rtc = get_rtc();
        if ((rtc == NULL) || (rtc_s == 0) || (rtc_s > 255)) {
            bm_test_log("sleep: usage sleep light rtc <1..255>");
            return 1;
        }
        cfg.timer_ms = (rtc_s + LIGHT_RTC_FALLBACK_S) * 1000U;
    } else if (argc >= 3) {
        cfg.timer_ms = (uint32_t)strtoul(argv[2], NULL, 10) * 1000U;
        cfg.wake_on_rtc = (argc >= 4) && (strcmp(argv[3], "nortc") == 0) ? false : true;
    } else {
        bm_test_log("sleep: usage sleep light <s> [nortc] | sleep light rtc <s>");
        return 1;
    }
    if (get_tca() == NULL) {
        bm_test_log("sleep: io_expander unavailable");
        return 1;
    }
    (void)get_rtc(); /* subscribe the RTC INT so a P16 wake-up is reported */
    if (rtc != NULL) {
        const esp_err_t ret = esp_metalio_rtc_start_timer(rtc, rtc_s);
        if (ret != ESP_OK) {
            bm_test_log("sleep: RTC timer failed: %s", esp_err_to_name(ret));
            return 1;
        }
    }
    bm_test_log("sleep: light sleep, timer %" PRIu32 " ms%s; the USB console drops until wake-up (then run "
                "`sleep last`)", cfg.timer_ms, (rtc != NULL) ? ", RTC timer armed" : "");
    const int64_t start = esp_timer_get_time();
    s_last_wake_err = esp_metalio_power_light_sleep(&cfg, &s_last_wake_causes);
    s_last_wake_slept_ms = (esp_timer_get_time() - start) / 1000;
    print_wake();
    return (s_last_wake_err == ESP_OK) ? 0 : 1;
}

static int sleep_deep(int argc, char **argv)
{
    esp_metalio_power_sleep_config_t cfg = ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT();
    uint32_t rtc_s = 0;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "yes") == 0) {
            continue;
        }
        if ((strcmp(argv[i], "rtc") == 0) && (i + 1 < argc)) {
            rtc_s = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "p14off") == 0) {
            cfg.drop_p14_boot_ref = true;
        } else {
            cfg.timer_ms = (uint32_t)strtoul(argv[i], NULL, 10) * 1000U;
        }
    }
    if (!confirmed(argc, argv)) {
        bm_test_log("sleep: deep sleep reboots the chip on wake-up (POWER key%s%s)",
                    (cfg.timer_ms != 0) ? ", ESP timer" : "", (rtc_s != 0) ? ", RTC timer on P16" : "");
        return 0;
    }
    if (get_tca() == NULL) {
        bm_test_log("sleep: io_expander unavailable");
        return 1;
    }
    if (rtc_s != 0) {
        void *rtc = get_rtc();
        const esp_err_t ret = (rtc != NULL) ? esp_metalio_rtc_start_timer(rtc, rtc_s) : ESP_ERR_INVALID_STATE;
        if (ret != ESP_OK) {
            bm_test_log("sleep: RTC timer failed: %s", esp_err_to_name(ret));
            return 1;
        }
    }
    bm_test_log("sleep: deep sleep now (timer %" PRIu32 " ms, rtc %" PRIu32 " s, p14off %d)", cfg.timer_ms, rtc_s,
                cfg.drop_p14_boot_ref);
    const esp_err_t ret = esp_metalio_power_deep_sleep(&cfg);
    bm_test_log("sleep: deep sleep failed: %s", esp_err_to_name(ret));
    return 1;
}

static int cmd_sleep(int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : "";
    if (strcmp(sub, "light") == 0) {
        return sleep_light(argc, argv);
    }
    if (strcmp(sub, "deep") == 0) {
        return sleep_deep(argc, argv);
    }
    if (strcmp(sub, "last") == 0) {
        print_wake();
        return 0;
    }
    bm_test_log("sleep: usage sleep light <s> [nortc] | light rtc <s> | deep [<s>] [rtc <s>] [p14off] | last");
    return 1;
}

#define POWEROFF_DEFAULT_DELAY_S (10)

static int cmd_poweroff(int argc, char **argv)
{
    /* `poweroff [pulse] yes [delay_s]`: the delay lets the tester unplug USB (the console) first. */
    uint32_t delay_s = POWEROFF_DEFAULT_DELAY_S;
    if ((argc >= 3) && (strcmp(argv[argc - 2], "yes") == 0)) {
        char *end = NULL;
        const unsigned long value = strtoul(argv[argc - 1], &end, 10);
        if ((end == argv[argc - 1]) || (*end != '\0') || (value > 120)) {
            bm_test_log("poweroff: delay must be 0..120 s");
            return 1;
        }
        delay_s = (uint32_t)value;
        --argc;
    }
    if ((argc > 1) && (strcmp(argv[1], "pulse") != 0) && (strcmp(argv[1], "yes") != 0)) {
        bm_test_log("poweroff: usage poweroff [pulse] (then the same command + yes). The BATFET cut is only used by "
                    "the low-battery protection (see `batguard`)");
        return 1;
    }
    if (!confirmed(argc, argv)) {
        bm_test_log("poweroff: P13 pulse train (stock power-off); unplug USB during the countdown to see it switch off");
        bm_test_log("poweroff: optional countdown: `... yes <delay_s>` (default %d s); the result log is lost once "
                    "USB is unplugged", POWEROFF_DEFAULT_DELAY_S);
        return 0;
    }
    if (get_tca() == NULL) {
        bm_test_log("poweroff: io_expander unavailable");
        return 1;
    }
    bm_test_log("poweroff: P13 pulses in %" PRIu32 " s, unplug USB now", delay_s);
    for (uint32_t left = delay_s; left > 0; --left) {
        bm_test_log("poweroff: %" PRIu32 "...", left);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    const esp_err_t ret = esp_metalio_power_off(ESP_METALIO_POWER_OFF_PULSE);
    bm_test_log("poweroff: still running: %s", esp_err_to_name(ret));
    return 1;
}

static bool s_batguard_auto_done = true;

static void batguard_cb(const esp_metalio_battery_guard_info_t *info, void *ctx)
{
    (void)ctx;
    bm_test_log("batguard: event %s reason=%s V=%u mV level=%u %% notice=%" PRIu32 " ms dry_run=%d",
                (info->event == ESP_METALIO_BATTERY_GUARD_EVENT_PENDING) ? "PENDING" : "CANCELLED",
                (info->reason == ESP_METALIO_BATTERY_GUARD_REASON_LOW_VOLTAGE) ? "low_voltage" : "empty",
                (unsigned)info->voltage_mv, (unsigned)info->level_pct, info->notice_ms, info->dry_run);
    if ((info->event == ESP_METALIO_BATTERY_GUARD_EVENT_PENDING) && s_batguard_auto_done) {
        /* A real application draws its notice and saves its state here first. */
        bm_test_log("batguard: notice_done -> %s", esp_err_to_name(esp_metalio_battery_guard_notice_done()));
    }
}

static void batguard_print(void)
{
    esp_metalio_battery_guard_state_t st = {0};
    const esp_err_t ret = esp_metalio_battery_guard_get_state(&st);
    bm_test_log("batguard: %s running=%d pending=%d tripped=%d input_power=%d dry_run=%d threshold=%u mV "
                "V=%u mV I=%d mA level=%u %%", esp_err_to_name(ret), st.running, st.pending, st.tripped,
                st.input_power, st.dry_run, (unsigned)st.low_mv, (unsigned)st.voltage_mv, st.current_ma,
                (unsigned)st.level_pct);
}

static int cmd_batguard(int argc, char **argv)
{
    /* The guard runs once both devices are up (init_skip): initialize them here. */
    if ((bm_test_get_device("fuel_gauge") == NULL) || (bm_test_get_device("charger") == NULL)) {
        bm_test_log("batguard: fuel_gauge / charger unavailable");
        return 1;
    }
    (void)esp_metalio_battery_guard_add_callback(batguard_cb, NULL);
    if ((argc < 2) || (strcmp(argv[1], "status") == 0)) {
        batguard_print();
        return 0;
    }
    if ((strcmp(argv[1], "test") == 0) && (argc >= 3)) {
        /* batguard test <mv> [dry|dryall] [hold]: dry never cuts; dryall also ignores the input power (USB). */
        const uint16_t mv = (uint16_t)strtoul(argv[2], NULL, 10);
        const bool dryall = (argc > 3) && (strcmp(argv[3], "dryall") == 0);
        const bool dry = dryall || ((argc > 3) && (strcmp(argv[3], "dry") == 0));
        s_batguard_auto_done = !((argc > 4) && (strcmp(argv[4], "hold") == 0));
        if (!dry) {
            bm_test_log("batguard: real test (no dry run) refused here: it cuts the battery");
            return 1;
        }
        const esp_err_t ret = esp_metalio_battery_guard_set_test(mv, dry, dryall);
        bm_test_log("batguard: test threshold %u mV dry=%d ignore_input=%d -> %s (notice_done %s)", (unsigned)mv, dry,
                    dryall, esp_err_to_name(ret), s_batguard_auto_done ? "at once" : "not sent: wait notice_ms");
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(argv[1], "reset") == 0) {
        s_batguard_auto_done = true;
        const esp_err_t ret = esp_metalio_battery_guard_set_test(0, false, false);
        bm_test_log("batguard: back to the configured threshold -> %s", esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    bm_test_log("batguard: usage batguard [status] | test <mv> dry|dryall [hold] | reset");
    return 1;
}

static esp_err_t power_selftest(void)
{
    if (get_tca() == NULL) {
        bm_test_log("power: bus unavailable");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = ESP_OK;
    const esp_err_t gauge_ack = esp_metalio_i2c_bus_probe(ESP_METALIO_FUEL_GAUGE_I2C_ADDR, 50);
    const esp_err_t rtc_ack = esp_metalio_i2c_bus_probe(ESP_METALIO_RTC_I2C_ADDR, 50);
    const esp_err_t chg_ack = esp_metalio_i2c_bus_probe(ESP_METALIO_CHARGER_I2C_ADDR, 50);
    bm_test_log("power: probe BQ27220 0x%02X -> %s, PCF8563 0x%02X -> %s, charger 0x%02X -> %s (info)",
                ESP_METALIO_FUEL_GAUGE_I2C_ADDR, esp_err_to_name(gauge_ack), ESP_METALIO_RTC_I2C_ADDR,
                esp_err_to_name(rtc_ack), ESP_METALIO_CHARGER_I2C_ADDR, esp_err_to_name(chg_ack));
    if (gauge_ack != ESP_OK) {
        result = gauge_ack;
    } else {
        const esp_err_t ret = bm_test_power_battery_print();
        if (ret != ESP_OK) {
            result = ret;
        }
    }
    if (rtc_ack != ESP_OK) {
        result = rtc_ack;
    } else {
        void *rtc = get_rtc();
        struct tm t = {0};
        const esp_err_t ret = (rtc != NULL) ? esp_metalio_rtc_get_time(rtc, &t, NULL) : ESP_ERR_INVALID_STATE;
        bm_test_log("power: rtc read -> %s", esp_err_to_name(ret));
        if (ret != ESP_OK) {
            result = ret;
        }
    }
    uint32_t refs = 0;
    (void)esp_metalio_power_rail_get_refs(ESP_METALIO_POWER_RAIL_P14, &refs);
    bm_test_log("power: P14 refs=%" PRIu32 " (kept on in light sleep)", refs);
    return result;
}

void bm_test_register_power(void)
{
    const esp_console_cmd_t bat = {
        .command = "bat",
        .help = "Battery: BatteryIface state, BQ27220 extras (current, temperature, raw SOC), charger status (read only)",
        .hint = NULL,
        .func = cmd_bat,
    };
    const esp_console_cmd_t rtc = {
        .command = "rtc",
        .help = "PCF8563: rtc get | set YYYY-MM-DD HH:MM:SS | alarm <s> (countdown, INT on P16) | alarmat HH:MM | "
        "cancel",
        .hint = NULL,
        .func = cmd_rtc,
    };
    const esp_console_cmd_t sleep = {
        .command = "sleep",
        .help = "sleep light <s> [nortc] | light rtc <s> | deep [<s>] [rtc <s>] [p14off] (asks to confirm) | last",
        .hint = NULL,
        .func = cmd_sleep,
    };
    const esp_console_cmd_t poweroff = {
        .command = "poweroff",
        .help = "Switch off: poweroff [pulse] (P13 pulses, asks to confirm)",
        .hint = NULL,
        .func = cmd_poweroff,
    };
    (void)bm_test_register_cmd(&bat);
    (void)bm_test_register_cmd(&rtc);
    (void)bm_test_register_cmd(&sleep);
    const esp_console_cmd_t batguard = {
        .command = "batguard",
        .help = "Low-battery protection: batguard [status] | test <mv> dry|dryall [hold] (never cuts) | reset",
        .hint = NULL,
        .func = cmd_batguard,
    };
    (void)bm_test_register_cmd(&poweroff);
    (void)bm_test_register_cmd(&batguard);
    (void)bm_test_add_selftest("power", power_selftest);
}
