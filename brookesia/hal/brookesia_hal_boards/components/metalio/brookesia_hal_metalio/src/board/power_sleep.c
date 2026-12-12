/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Sleep / wake-up / power-off. Order follows the stock firmware power_hw.cc (v2.0.83, MIT): park the panel, mask
 * the keys, check the INT line, arm the wake-up sources, sleep, then restore (panel before the hooks). Re-written.
 */
#include <inttypes.h>
#include <stdio.h>
#include "esp_board_manager.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_metalio/board/power.h"
#include "brookesia/hal_metalio/board/power_fuel_gauge.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "power_private.h"
#if __has_include("brookesia/hal_metalio/board/light_frontlight.h")
#include "brookesia/hal_metalio/board/light_frontlight.h"
#include "brookesia/hal_metalio/board/light_vibrator.h"
#define POWER_OFF_HAS_LIGHT 1
#else
#define POWER_OFF_HAS_LIGHT 0
#endif
#if __has_include("brookesia/hal_metalio/board/audio.h")
#include "brookesia/hal_metalio/board/audio.h"
#define POWER_OFF_HAS_AUDIO 1
#else
#define POWER_OFF_HAS_AUDIO 0
#endif

static const char *TAG = "metalio_power";

#define INT_HIGH_POLLS        (30)
#define INT_HIGH_POLL_MS      (20)
#define PULSE_HALF_PERIOD_MS  (100) /* stock PWR_PULSE_INTERVAL_MS */
#define PULSE_COUNT           (15)  /* stock PWR_PULSE_COUNT */
#define PULSE_TRAIN_GAP_MS    (200)
#define BATFET_WAIT_MS        (2000)
#define SLEEP_BUS_LOCK_MS     (200)
#define POWER_OFF_MUTEX_MS    (5000)
#define BATFET_MAX_CURRENT_MA (5) /* stock charger_vreg_task: ima <= 5, ibat_to_ma() clamps discharge to 0 */
#define CHARGER_REG_STATUS1   (0x1E)
#define CHARGER_REG_CTRL3     (0x18)
#define CHARGER_BATFET_OFF    (0x01) /* stock cx25601n_enter_batfet_shutdown(): whole register = 0x01 */

typedef struct {
    esp_metalio_power_prepare_hook_t prepare;
    esp_metalio_power_resume_hook_t resume;
    void *ctx;
} sleep_hook_t;

static sleep_hook_t s_hooks[ESP_METALIO_POWER_SLEEP_HOOK_MAX];
static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t get_mutex(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
    return s_mutex;
}

static void *get_tca(void)
{
    void *tca = NULL;
    if ((esp_board_manager_get_device_handle("io_expander", &tca) != ESP_OK)) {
        return NULL;
    }
    return tca;
}

esp_err_t esp_metalio_power_add_sleep_hook(esp_metalio_power_prepare_hook_t prepare,
                                           esp_metalio_power_resume_hook_t resume, void *user_ctx)
{
    if ((prepare == NULL) && (resume == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t mutex = get_mutex();
    xSemaphoreTake(mutex, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_NO_MEM;
    int free_slot = -1;
    for (int i = 0; i < ESP_METALIO_POWER_SLEEP_HOOK_MAX; ++i) {
        const sleep_hook_t *h = &s_hooks[i];
        if ((h->prepare == prepare) && (h->resume == resume) && (h->ctx == user_ctx) &&
                ((h->prepare != NULL) || (h->resume != NULL))) {
            ret = ESP_ERR_INVALID_STATE;
            free_slot = -1;
            break;
        }
        if ((h->prepare == NULL) && (h->resume == NULL) && (free_slot < 0)) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        s_hooks[free_slot] = (sleep_hook_t) {
            .prepare = prepare, .resume = resume, .ctx = user_ctx
        };
        ret = ESP_OK;
    }
    xSemaphoreGive(mutex);
    return ret;
}

esp_err_t esp_metalio_power_remove_sleep_hook(esp_metalio_power_prepare_hook_t prepare,
                                              esp_metalio_power_resume_hook_t resume, void *user_ctx)
{
    if ((prepare == NULL) && (resume == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t mutex = get_mutex();
    xSemaphoreTake(mutex, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < ESP_METALIO_POWER_SLEEP_HOOK_MAX; ++i) {
        sleep_hook_t *h = &s_hooks[i];
        if ((h->prepare == prepare) && (h->resume == resume) && (h->ctx == user_ctx)) {
            *h = (sleep_hook_t) {
                0
            };
            ret = ESP_OK;
            break;
        }
    }
    xSemaphoreGive(mutex);
    return ret;
}

/* Undo the hooks [0, count) in reverse order. */
static void resume_hooks(int count)
{
    for (int i = count - 1; i >= 0; --i) {
        if (s_hooks[i].resume != NULL) {
            s_hooks[i].resume(s_hooks[i].ctx);
        }
    }
}

typedef struct {
    void *tca;
    bool deep;
    int hooks_done;
    bool panel_parked;
    bool p16_masked;
    uint8_t rtc_saved;
    bool wake_armed;
    bool timer_armed;
} sleep_ctx_t;

static void restore(sleep_ctx_t *ctx)
{
    if (ctx->wake_armed) {
        esp_err_t ret = ctx->deep ? esp_metalio_io_expander_enable_deep_wakeup(ctx->tca, false) :
                        esp_metalio_io_expander_enable_wakeup(ctx->tca, false);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Disarm INT wake-up: %s", esp_err_to_name(ret));
        }
        ctx->wake_armed = false;
    }
    if (ctx->timer_armed) {
        (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
        ctx->timer_armed = false;
    }
    /* Reverse of prepare(): the panel resume switches P05 (screen/touch power) on again before P16 and the hooks,
     * so the input hook un-pauses the touch only once the controller has power. */
    if (ctx->panel_parked) {
        const esp_err_t ret = esp_metalio_panel_resume();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Panel resume: %s", esp_err_to_name(ret));
        }
        ctx->panel_parked = false;
    }
    if (ctx->p16_masked) {
        const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(metalio_power_rtc_int_pin());
        esp_err_t ret = esp_metalio_io_expander_set_direction(ctx->tca, bit, bit);
        if (ret == ESP_OK) {
            ret = metalio_power_rtc_unmask_int(ctx->rtc_saved);
        }
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "P16 restore: %s", esp_err_to_name(ret));
        }
        ctx->p16_masked = false;
    }
    resume_hooks(ctx->hooks_done);
    ctx->hooks_done = 0;
}

static bool wait_int_high(void *tca)
{
    for (int i = 0; i < INT_HIGH_POLLS; ++i) {
        int level = 0;
        /* Reads GPIO2 only (no I2C, does not release the TCA INT); fails if there is no INT line. */
        if (esp_metalio_io_expander_int_line_level(tca, &level) != ESP_OK) {
            return false;
        }
        if (level != 0) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(INT_HIGH_POLL_MS));
    }
    return false;
}

/* Steps 1..7 of power.h. On error everything done so far is undone (restore() checks each flag). */
static esp_err_t prepare(sleep_ctx_t *ctx, const esp_metalio_power_sleep_config_t *cfg)
{
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    esp_err_t ret = ESP_OK;
    for (int i = 0; i < ESP_METALIO_POWER_SLEEP_HOOK_MAX; ++i) {
        if (s_hooks[i].prepare != NULL) {
            ret = s_hooks[i].prepare(ctx->deep, s_hooks[i].ctx);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Sleep hook %d failed: %s", i, esp_err_to_name(ret));
                restore(ctx);
                return ret;
            }
        }
        ctx->hooks_done = i + 1;
    }

    if (!cfg->wake_on_rtc && (metalio_power_rtc_get_handle() != NULL)) {
        ret = metalio_power_rtc_mask_int(&ctx->rtc_saved);
        if (ret == ESP_OK) {
            ctx->p16_masked = true; /* restore(): P16 back to input first, RTC interrupts re-enabled only then */
            const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(metalio_power_rtc_int_pin());
            /* Hold the idle level read now: P16 polarity differs between board revisions (active high on the
             * user's unit, HW 2026-11-28); driving a fixed 1 would fight the line. RTC interrupts are masked. */
            bool high = false;
            ret = esp_metalio_io_expander_get_level(ctx->tca, metalio_power_rtc_int_pin(),
                                                    &high);
            if (ret == ESP_OK) {
                ret = esp_metalio_io_expander_write_outputs(ctx->tca, bit, high ? bit : 0);
            }
            if (ret == ESP_OK) {
                ret = esp_metalio_io_expander_set_direction(ctx->tca, bit, 0);
            }
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "P16 mask failed: %s", esp_err_to_name(ret));
            restore(ctx);
            return ret;
        }
    }

    /* Panel last (stock CutStandbyRails cuts P5 at the end): the hooks above (touch pause, accel INT1 release)
     * still talk to powered chips. Before the INT line check: masking P07 may itself raise INT. */
    ret = esp_metalio_panel_prepare_sleep();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Panel park failed: %s", esp_err_to_name(ret));
        restore(ctx);
        return ret;
    }
    ctx->panel_parked = true;

    if (cfg->wake_on_int && !wait_int_high(ctx->tca)) {
        ESP_LOGE(TAG, "INT line still low, not sleeping");
        restore(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    if (cfg->timer_ms != 0) {
        ret = esp_sleep_enable_timer_wakeup((uint64_t)cfg->timer_ms * 1000ULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Timer wake-up: %s", esp_err_to_name(ret));
            restore(ctx);
            return ret;
        }
        ctx->timer_armed = true;
    }
    if (cfg->wake_on_int) {
        ret = ctx->deep ? esp_metalio_io_expander_enable_deep_wakeup(ctx->tca, true) :
              esp_metalio_io_expander_enable_wakeup(ctx->tca, true);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "INT wake-up: %s", esp_err_to_name(ret));
            restore(ctx);
            return ret;
        }
        ctx->wake_armed = true;
    }
    return ESP_OK;
}

static esp_err_t check_config(const esp_metalio_power_sleep_config_t *cfg)
{
    if (!cfg->wake_on_int && (cfg->timer_ms == 0)) {
        return ESP_ERR_INVALID_ARG; /* would never wake up */
    }
    if (cfg->wake_on_rtc && !cfg->wake_on_int) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t esp_metalio_power_light_sleep(const esp_metalio_power_sleep_config_t *config,
                                        uint32_t *wakeup_causes)
{
    const esp_metalio_power_sleep_config_t def = ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT();
    const esp_metalio_power_sleep_config_t *cfg = (config != NULL) ? config : &def;
    esp_err_t ret = check_config(cfg);
    if (ret != ESP_OK) {
        return ret;
    }
    sleep_ctx_t ctx = {.tca = get_tca(), .deep = false};
    if (ctx.tca == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    SemaphoreHandle_t mutex = get_mutex();
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    ret = prepare(&ctx, cfg);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Light sleep (timer %u ms, int %d, rtc %d)", (unsigned)cfg->timer_ms, cfg->wake_on_int,
                 cfg->wake_on_rtc);
        fflush(stdout);
        uint32_t wake = 0;
        /* Hold the (recursive) bus lock so no esp_metalio_i2c_bus_* / io_expander transfer is cut by the sleep
         * (standard Board Manager devices on I2C1 do not take it). Released before restore(), which calls the
         * panel (not allowed under the bus lock). */
        if (!esp_metalio_i2c_bus_lock(SLEEP_BUS_LOCK_MS)) {
            ESP_LOGE(TAG, "Bus busy, not sleeping");
            ret = ESP_ERR_TIMEOUT;
        } else {
            ret = esp_light_sleep_start();
            metalio_power_s31_sleep_done();
            wake = esp_sleep_get_wakeup_causes();
            esp_metalio_i2c_bus_unlock();
        }
        if (wakeup_causes != NULL) {
            *wakeup_causes = wake;
        }
        restore(&ctx);
        ESP_LOGI(TAG, "Woke up: %s, causes 0x%08" PRIx32, esp_err_to_name(ret), wake);
    }
    xSemaphoreGive(mutex);
    return ret;
}

esp_err_t esp_metalio_power_deep_sleep(const esp_metalio_power_sleep_config_t *config)
{
    const esp_metalio_power_sleep_config_t def = ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT();
    const esp_metalio_power_sleep_config_t *cfg = (config != NULL) ? config : &def;
    esp_err_t ret = check_config(cfg);
    if (ret != ESP_OK) {
        return ret;
    }
    sleep_ctx_t ctx = {.tca = get_tca(), .deep = true};
    if (ctx.tca == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    SemaphoreHandle_t mutex = get_mutex();
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    bool p14_dropped = false;
    bool p14_off = false;
    bool p14_touched = false;
    ret = prepare(&ctx, cfg);
    if ((ret == ESP_OK) && cfg->drop_p14_boot_ref) {
        /* After the hooks (audio switches the amplifier off first) and the panel park (P14 feeds the TPS65185);
         * on a prepare error P14 is left untouched. */
        const esp_err_t drop = esp_metalio_power_rail_release_for_deep_sleep(ESP_METALIO_POWER_RAIL_P14, &p14_dropped,
                                                                             &p14_off);
        p14_touched = true;
        uint32_t refs = 0;
        (void)esp_metalio_power_rail_get_refs(ESP_METALIO_POWER_RAIL_P14, &refs);
        ESP_LOGI(TAG, "P14 for deep sleep: %s, boot ref %s, refs now %u, rail %s", esp_err_to_name(drop),
                 p14_dropped ? "dropped" : "already gone", (unsigned)refs, p14_off ? "off" : "on");
    }
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Deep sleep (timer %u ms, int %d, rtc %d)", (unsigned)cfg->timer_ms, cfg->wake_on_int,
                 cfg->wake_on_rtc);
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(20));
        /* Hold the (recursive) bus lock so no esp_metalio_i2c_bus_* / io_expander transfer is cut by the sleep
         * (standard Board Manager devices on I2C1 do not take it). */
        if (!esp_metalio_i2c_bus_lock(SLEEP_BUS_LOCK_MS)) {
            ESP_LOGE(TAG, "Bus busy, not sleeping");
            if (p14_touched) {
                /* Before the panel resume (P14 feeds the TPS65185): one acquire drives P14 high again if it was
                 * cut or its level is unknown (waits the min-off time; the panel is still parked), the release
                 * leaves it kept on with no reference held. */
                esp_err_t acq = esp_metalio_power_rail_acquire(ESP_METALIO_POWER_RAIL_P14);
                if (acq == ESP_OK) {
                    acq = esp_metalio_power_rail_release(ESP_METALIO_POWER_RAIL_P14);
                }
                ESP_LOGW(TAG, "Deep sleep aborted: P14 back on (%s)", esp_err_to_name(acq));
            }
            restore(&ctx);
            ret = ESP_ERR_TIMEOUT;
        } else {
            esp_deep_sleep_start(); /* does not return */
        }
    }
    xSemaphoreGive(mutex);
    return ret;
}

static esp_err_t power_off_pulse(void *tca)
{
    const uint8_t p13 = ESP_METALIO_IO_EXPANDER_P13;
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(p13);
    esp_err_t ret = esp_metalio_io_expander_write_outputs(tca, bit, 0);
    if (ret == ESP_OK) {
        ret = esp_metalio_io_expander_set_direction(tca, bit, 0);
    }
    if (ret != ESP_OK) {
        return ret;
    }
    for (int train = 0; train < ESP_METALIO_POWER_OFF_PULSE_TRAINS; ++train) {
        ESP_LOGW(TAG, "Power-off: P13 pulse train %d/%d", train + 1, ESP_METALIO_POWER_OFF_PULSE_TRAINS);
        for (int i = 0; i < PULSE_COUNT; ++i) {
            ret = esp_metalio_io_expander_set_level(tca, p13, true);
            vTaskDelay(pdMS_TO_TICKS(PULSE_HALF_PERIOD_MS));
            /* Always try to end the pulse low, even after a failed high write. */
            for (int attempt = 0; attempt < 3; ++attempt) {
                if (esp_metalio_io_expander_set_level(tca, p13, false) == ESP_OK) {
                    break;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(PULSE_HALF_PERIOD_MS));
        }
        vTaskDelay(pdMS_TO_TICKS(PULSE_TRAIN_GAP_MS));
    }
    ESP_LOGE(TAG, "Power-off: still running after %d pulse trains (last write %s)",
             ESP_METALIO_POWER_OFF_PULSE_TRAINS, esp_err_to_name(ret));
    return ESP_ERR_TIMEOUT;
}

/* Low-battery path only (stock cx25601n_enter_batfet_shutdown, called by the battery protection). */
static esp_err_t battery_cut(void)
{
    uint8_t addr = 0;
    if (!metalio_power_charger_get_addr(&addr)) {
        ESP_LOGE(TAG, "Battery cut: `charger` device not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    /* As the stock charger_vreg_task: only without input power and without charging. */
    uint8_t status1 = 0;
    esp_err_t ret = esp_metalio_i2c_bus_read_reg(addr, CHARGER_REG_STATUS1, &status1, 1, false, 20);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Battery cut: charger STATUS1 read failed: %s", esp_err_to_name(ret));
        return ret;
    }
    const uint8_t vbus_stat = (uint8_t)(status1 & 0x07);
    const uint8_t chg_stat = (uint8_t)((status1 >> 3) & 0x03);
    if ((vbus_stat != 0) || (chg_stat != 0)) {
        ESP_LOGE(TAG, "Battery cut: input power present (VBUS_STAT=%u CHG_STAT=%u), BATFET not switched off",
                 vbus_stat, chg_stat);
        return ESP_ERR_INVALID_STATE;
    }
    void *gauge = metalio_power_fuel_gauge_get_handle();
    uint16_t mv = 0;
    int16_t ma = 0;
    if ((gauge == NULL) || (esp_metalio_fuel_gauge_read_vi(gauge, &mv, &ma) != ESP_OK)) {
        ESP_LOGE(TAG, "Battery cut: gauge unreadable, BATFET not switched off");
        return ESP_ERR_INVALID_STATE;
    }
    if (ma > BATFET_MAX_CURRENT_MA) {
        /* Only a charging (positive) current blocks it; any discharge current is fine. */
        ESP_LOGE(TAG, "Battery cut: charging current %d mA (> %d mA), BATFET not switched off", ma,
                 BATFET_MAX_CURRENT_MA);
        return ESP_ERR_INVALID_STATE;
    }
    /* Whole register = 0x01, exactly as the stock cx25601n_enter_batfet_shutdown() (it does not read-modify-write;
     * other REG0x18 bits are cleared, as there). */
    const uint8_t value = CHARGER_BATFET_OFF;
    ESP_LOGW(TAG, "Battery cut: charger REG0x%02X = 0x%02X (BATFET off)", CHARGER_REG_CTRL3, value);
    fflush(stdout);
    ret = esp_metalio_i2c_bus_write_reg(addr, CHARGER_REG_CTRL3, &value, 1, 100);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Battery cut: BATFET write failed: %s", esp_err_to_name(ret));
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(BATFET_WAIT_MS));
    ESP_LOGE(TAG, "Battery cut: still running after BATFET off, P13 pulses next");
    return ESP_ERR_INVALID_STATE;
}

static esp_err_t power_off_locked(void *tca, bool battery_first);

static esp_err_t power_off_run(bool battery_first)
{
    void *tca = get_tca();
    if (!battery_first && (tca == NULL)) {
        return ESP_ERR_INVALID_STATE;
    }
    /* The low-battery guard calls this from its own task: never overlap a light/deep sleep or another power-off. */
    SemaphoreHandle_t mutex = get_mutex();
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(POWER_OFF_MUTEX_MS)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t ret = power_off_locked(tca, battery_first);
    xSemaphoreGive(mutex);
    return ret;
}

static esp_err_t power_off_locked(void *tca, bool battery_first)
{
    /* Stock PwrOffTask (power_hw.cc v2.0.83): amplifier off, front light ForceAllLow before the pulse train. The
     * motor is stopped too (P03 latch 0). Errors are not fatal: power goes away anyway. */
#if POWER_OFF_HAS_AUDIO
    const bool pa_was_on = esp_metalio_bt_audio_pa_is_on();
    const esp_err_t pa = esp_metalio_bt_audio_set_pa(false);
    if (pa != ESP_OK) {
        ESP_LOGW(TAG, "Power-off: PA off failed: %s", esp_err_to_name(pa));
    }
#endif
#if POWER_OFF_HAS_LIGHT
    const esp_err_t fl = esp_metalio_frontlight_prepare_sleep(true);
    (void)esp_metalio_vibrator_prepare_sleep();
#endif
    const esp_err_t park = esp_metalio_panel_prepare_sleep();
    if (park != ESP_OK) {
        ESP_LOGW(TAG, "Power-off: panel park failed: %s", esp_err_to_name(park));
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (battery_first) {
        ret = battery_cut();
    }
    if (tca != NULL) {
        /* Stock BatteryShutdownTask: RequestPowerOff() after the BATFET shutdown (also when it was refused). */
        ret = power_off_pulse(tca);
    }
    /* Still running (refused or failed): give the board back. The motor is not restarted. */
    if (park == ESP_OK) {
        (void)esp_metalio_panel_resume();
    }
#if POWER_OFF_HAS_LIGHT
    (void)fl;
    (void)esp_metalio_frontlight_resume(); /* always: releases the GPIO6/7 holds even after a failed prepare */
#endif
#if POWER_OFF_HAS_AUDIO
    if (pa_was_on) {
        const esp_err_t pa_on = esp_metalio_bt_audio_set_pa(true);
        if (pa_on != ESP_OK) {
            ESP_LOGW(TAG, "Power-off aborted: PA back on failed: %s", esp_err_to_name(pa_on));
        }
    }
#endif
    return ret;
}

esp_err_t esp_metalio_power_off(esp_metalio_power_off_mode_t mode)
{
    if (mode != ESP_METALIO_POWER_OFF_PULSE) {
        return ESP_ERR_INVALID_ARG;
    }
    return power_off_run(false);
}

esp_err_t metalio_power_off_battery(void)
{
    return power_off_run(true);
}
