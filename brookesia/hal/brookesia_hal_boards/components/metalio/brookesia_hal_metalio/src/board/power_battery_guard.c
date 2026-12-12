/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Low-battery protection. Policy from the stock firmware cx25601n.cc (v2.0.83, MIT: charger_vreg_task battery
 * protect, kUvBatfetShutdownMv 3100, re-arm at +100 mV, input power = VBUS_STAT 0 + not charging + ima <= 5;
 * BatteryShutdownTask: notice, BATFET shutdown, then RequestPowerOff). Re-written, no code copied.
 */
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/power_battery_guard.h"
#include "brookesia/hal_metalio/board/power_fuel_gauge.h"
#include "power_private.h"

static const char *TAG = "metalio_batguard";

#define DEFAULT_LOW_MV      (3100) /* stock kUvBatfetShutdownMv */
#define DEFAULT_NOTICE_MS   (5000)
#define REARM_MARGIN_MV     (100)  /* stock: re-arm above kUvBatfetShutdownMv + 100 */
#define MIN_VALID_MV        (2500) /* stock: readings below are ignored */
#define MAX_CHARGE_MA       (5)    /* stock: ima <= 5 */
#define PERIOD_MS           (10000)
#define FAST_PERIOD_MS      (2000)
#define FAST_MARGIN_MV      (300)
#define TASK_STACK          (4096)
#define TASK_PRIO           (5)    /* stock charger_vreg_task */
#define EMPTY_READINGS      (3)    /* stock filters the level (FilterPush/ApplyMonoStep): one dip is not 0 % */
#define REG_STATUS1         (0x1E)

#define NOTIFY_CHECK        (1u << 0)
#define NOTIFY_DONE         (1u << 1)

typedef struct {
    esp_metalio_battery_guard_cb_t cb;
    void *ctx;
} guard_cb_t;

static guard_cb_t s_cbs[ESP_METALIO_BATTERY_GUARD_CB_MAX];
static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_task;
static esp_metalio_battery_guard_config_t s_cfg;
static esp_metalio_battery_guard_state_t s_state;
static uint16_t s_test_low_mv;
static bool s_ignore_input;

static void lock(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mutex);
}

static uint16_t low_mv_locked(void)
{
    return (s_test_low_mv != 0) ? s_test_low_mv : s_cfg.low_mv;
}

/* Stock: no input power when VBUS_STAT == 0, CHG_STAT not charging and the current <= +5 mA. Unreadable
 * charger: treated as input power (never cut on doubt). */
static bool input_power(int16_t current_ma)
{
    uint8_t addr = 0;
    uint8_t status1 = 0;
    if (!metalio_power_charger_get_addr(&addr) ||
            (esp_metalio_i2c_bus_read_reg(addr, REG_STATUS1, &status1, 1, false, 50) != ESP_OK)) {
        return true;
    }
    const uint8_t vbus_stat = (uint8_t)(status1 & 0x07);
    const uint8_t chg_stat = (uint8_t)((status1 >> 3) & 0x03);
    return (vbus_stat != 0) || (chg_stat != 0) || (current_ma > MAX_CHARGE_MA);
}

static void notify(const esp_metalio_battery_guard_info_t *info)
{
    guard_cb_t cbs[ESP_METALIO_BATTERY_GUARD_CB_MAX];
    lock();
    memcpy(cbs, s_cbs, sizeof(cbs));
    unlock();
    for (int i = 0; i < ESP_METALIO_BATTERY_GUARD_CB_MAX; ++i) {
        if (cbs[i].cb != NULL) {
            cbs[i].cb(info, cbs[i].ctx);
        }
    }
}

static void fire(esp_metalio_battery_guard_reason_t reason, uint16_t mv, uint8_t level)
{
    lock();
    const uint32_t notice_ms = s_cfg.notice_ms;
    const bool dry_run = s_state.dry_run;
    s_state.pending = true;
    unlock();
    ESP_LOGW(TAG, "Battery protect: %s, %u mV, %u %%: cut in %u ms%s",
             (reason == ESP_METALIO_BATTERY_GUARD_REASON_LOW_VOLTAGE) ? "low voltage" : "empty", (unsigned)mv,
             (unsigned)level, (unsigned)notice_ms, dry_run ? " (dry run)" : "");
    esp_metalio_battery_guard_info_t info = {
        .event = ESP_METALIO_BATTERY_GUARD_EVENT_PENDING, .reason = reason, .voltage_mv = mv, .level_pct = level,
        .notice_ms = notice_ms, .dry_run = dry_run,
    };
    (void)xTaskNotifyStateClear(NULL);
    (void)ulTaskNotifyValueClear(NULL, UINT32_MAX);
    notify(&info);
    /* Wait for notice_done() (or the deadline); a plain re-check request does not end the notice. */
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(notice_ms);
    bool done = false;
    while (!done) {
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= limit) {
            break;
        }
        uint32_t bits = 0;
        if (xTaskNotifyWait(0, NOTIFY_DONE | NOTIFY_CHECK, &bits, limit - elapsed) == pdTRUE) {
            done = (bits & NOTIFY_DONE) != 0;
        }
    }

    uint16_t now_mv = mv;
    int16_t now_ma = 0;
    void *gauge = metalio_power_fuel_gauge_get_handle();
    const bool read_ok = (gauge != NULL) && (esp_metalio_fuel_gauge_read_vi(gauge, &now_mv, &now_ma) == ESP_OK);
    lock();
    const bool ignore = s_ignore_input;
    unlock();
    const bool power_in = !ignore && (!read_ok || input_power(now_ma));
    if (power_in || dry_run) {
        ESP_LOGW(TAG, "Battery protect: %s, battery not cut",
                 dry_run ? "dry run" : (read_ok ? "input power appeared" : "gauge read failed"));
        lock();
        s_state.pending = false;
        s_state.input_power = power_in;
        if (power_in) {
            s_state.tripped = false; /* unplugged again later: fire again */
        }
        unlock();
        info.event = ESP_METALIO_BATTERY_GUARD_EVENT_CANCELLED;
        info.voltage_mv = now_mv;
        info.notice_ms = 0;
        notify(&info);
        return;
    }
    const esp_err_t ret = metalio_power_off_battery();
    /* Only reached while the board still runs (cut refused or failed, pulses done). */
    ESP_LOGE(TAG, "Battery protect: still running after the cut: %s", esp_err_to_name(ret));
    lock();
    s_state.pending = false;
    unlock();
}

static void guard_task(void *arg)
{
    (void)arg;
    uint32_t period = 0; /* first reading right away, so the status bar has a level at boot */
    uint32_t empty_count = 0;
    bool warned = false;
    for (;;) {
        uint32_t bits = 0;
        (void)xTaskNotifyWait(0, NOTIFY_CHECK | NOTIFY_DONE, &bits, pdMS_TO_TICKS(period));
        void *gauge = metalio_power_fuel_gauge_get_handle();
        uint8_t addr = 0;
        uint16_t mv = 0;
        int16_t ma = 0;
        if ((gauge == NULL) || !metalio_power_charger_get_addr(&addr)) {
            if (!warned) {
                ESP_LOGW(TAG, "Battery protect idle: %s not initialized", (gauge == NULL) ? "fuel_gauge" : "charger");
                warned = true;
            }
            period = PERIOD_MS;
            continue;
        }
        warned = false;
        if (esp_metalio_fuel_gauge_read_vi(gauge, &mv, &ma) != ESP_OK) {
            period = PERIOD_MS;
            continue;
        }
        const uint8_t level = esp_metalio_battery_percent_from_mv(mv, ma > MAX_CHARGE_MA);
        const bool valid = (mv >= MIN_VALID_MV);
        const bool power_now = input_power(ma); /* every reading: the UI shows charging from it */
        lock();
        s_state.input_power = power_now;
        const uint16_t low_mv = low_mv_locked();
        const bool ignore = s_ignore_input;
        s_state.voltage_mv = mv;
        s_state.current_ma = ma;
        s_state.level_pct = level;
        s_state.low_mv = low_mv;
        const bool low = valid && (mv <= low_mv);
        empty_count = (valid && (level == 0)) ? (empty_count + 1) : 0;
        const bool empty = (empty_count >= EMPTY_READINGS);
        if (s_state.tripped && !empty && (mv > (uint32_t)low_mv + REARM_MARGIN_MV)) {
            s_state.tripped = false;
            ESP_LOGI(TAG, "Battery protect re-armed (%u mV)", (unsigned)mv);
        }
        const bool tripped = s_state.tripped;
        unlock();
        period = (valid && (mv <= (uint32_t)low_mv + FAST_MARGIN_MV)) ? FAST_PERIOD_MS : PERIOD_MS;
        if (tripped || !(low || empty)) {
            continue;
        }
        const bool power_in = !ignore && input_power(ma);
        lock();
        s_state.input_power = power_in;
        if (!power_in) {
            s_state.tripped = true;
        }
        unlock();
        if (!power_in) {
            empty_count = 0;
            fire(low ? ESP_METALIO_BATTERY_GUARD_REASON_LOW_VOLTAGE : ESP_METALIO_BATTERY_GUARD_REASON_EMPTY, mv, level);
        }
    }
}

esp_err_t metalio_battery_guard_start(const esp_metalio_battery_guard_config_t *config)
{
    if ((config == NULL) || !config->enabled) {
        return ESP_OK;
    }
    lock();
    if (s_task != NULL) {
        unlock();
        return ESP_OK; /* charger re-initialized: the task keeps running with its first config */
    }
    s_cfg = *config;
    if (s_cfg.low_mv == 0) {
        s_cfg.low_mv = DEFAULT_LOW_MV;
    }
    if (s_cfg.notice_ms == 0) {
        s_cfg.notice_ms = DEFAULT_NOTICE_MS;
    }
    s_state.low_mv = s_cfg.low_mv;
    const BaseType_t ok = xTaskCreate(guard_task, "batguard", TASK_STACK, NULL, TASK_PRIO, &s_task);
    s_state.running = (ok == pdPASS);
    unlock();
    if (ok != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "Battery protect task not started");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Battery protect on: cut at <= %u mV or 0 %% without input power, notice %u ms",
             (unsigned)s_cfg.low_mv, (unsigned)s_cfg.notice_ms);
    return ESP_OK;
}

esp_err_t esp_metalio_battery_guard_add_callback(esp_metalio_battery_guard_cb_t cb, void *user_ctx)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_ERR_NO_MEM;
    lock();
    for (int i = 0; i < ESP_METALIO_BATTERY_GUARD_CB_MAX; ++i) {
        if ((s_cbs[i].cb == cb) && (s_cbs[i].ctx == user_ctx)) {
            ret = ESP_OK;
            break;
        }
    }
    for (int i = 0; (ret != ESP_OK) && (i < ESP_METALIO_BATTERY_GUARD_CB_MAX); ++i) {
        if (s_cbs[i].cb == NULL) {
            s_cbs[i] = (guard_cb_t) {
                .cb = cb, .ctx = user_ctx
            };
            ret = ESP_OK;
        }
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_battery_guard_remove_callback(esp_metalio_battery_guard_cb_t cb, void *user_ctx)
{
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    lock();
    for (int i = 0; i < ESP_METALIO_BATTERY_GUARD_CB_MAX; ++i) {
        if ((s_cbs[i].cb == cb) && (s_cbs[i].ctx == user_ctx)) {
            s_cbs[i] = (guard_cb_t) {
                0
            };
            ret = ESP_OK;
        }
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_battery_guard_notice_done(void)
{
    lock();
    const bool pending = s_state.pending;
    TaskHandle_t task = s_task;
    unlock();
    if (!pending || (task == NULL)) {
        return ESP_ERR_INVALID_STATE;
    }
    (void)xTaskNotify(task, NOTIFY_DONE, eSetBits);
    return ESP_OK;
}

esp_err_t esp_metalio_battery_guard_get_state(esp_metalio_battery_guard_state_t *state)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    *state = s_state;
    unlock();
    return state->running ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_battery_guard_set_test(uint16_t low_mv, bool dry_run, bool ignore_input_power)
{
    if (ignore_input_power && !dry_run) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    TaskHandle_t task = s_task;
    if (task != NULL) {
        s_test_low_mv = low_mv;
        s_state.dry_run = dry_run;
        s_ignore_input = ignore_input_power;
        s_state.tripped = false;
        s_state.low_mv = low_mv_locked();
    }
    unlock();
    if (task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(TAG, "Battery protect test: threshold %u mV, dry run %d, ignore input power %d",
             (unsigned)((low_mv != 0) ? low_mv : s_cfg.low_mv), dry_run, ignore_input_power);
    (void)xTaskNotify(task, NOTIFY_CHECK, eSetBits);
    return ESP_OK;
}
