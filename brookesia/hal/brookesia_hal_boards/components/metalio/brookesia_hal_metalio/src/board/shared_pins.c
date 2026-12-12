/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared TCA pins. Policy and timings from the stock firmware code (Metalio-E-INK4-Plus v2.0.83, MIT): P14 is
 * driven high at boot (epd_board init) and not power-cycled then; rail settle 80 ms; a BT power reset keeps P14
 * low 3 s while the motor discharges it for 3 s (bt_power_reset, kBtResetLowMs, POWER_DISCHARGE_MOTOR_PULSE_MS)
 * with refreshes blocked (power_hw.cc EpdFlashGuard); touch reset low 10 ms / 300 ms after release.
 * P14 also feeds the TPS65185 (measured: with P14 low the TPS65185 does not answer on I2C), so like the stock
 * firmware it stays on while the chip runs: the last reference does not switch it off; only a BT reset cycle
 * (refreshes blocked) or esp_metalio_power_rail_release_for_deep_sleep() (panel parked) does.
 */
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "io_expander_private.h"

static const char *TAG = "metalio_shared_pins";

typedef struct {
    uint8_t pin;
    bool state_known;    /* Boot state read from the expander */
    bool boot_ref;       /* Rail was already on at boot: one implicit reference */
    bool off_pending;    /* Last switch-off failed: retried on the next release */
    bool on_pending;     /* Switch-on after a cycle failed: retried by the next acquire */
    bool keep_awake;     /* Never switched off by the last release while the chip runs (P14: TPS65185 supply) */
    bool kept_on;        /* No reference left, but the rail is still on (keep_awake) */
    uint32_t refs;       /* Includes the boot reference */
    int64_t off_since_us;/* Time the rail was last driven low (0: unknown / never) */
} rail_t;

static rail_t s_rails[ESP_METALIO_POWER_RAIL_NUM] = {
    [ESP_METALIO_POWER_RAIL_P14] = {.pin = ESP_METALIO_IO_EXPANDER_P14, .keep_awake = true},
};

static StaticSemaphore_t s_rail_mutex_storage;
static SemaphoreHandle_t s_rail_mutex;   /* Rails (held across settle / cycle delays) */
static StaticSemaphore_t s_reset_mutex_storage;
static SemaphoreHandle_t s_reset_mutex;  /* Shared reset P12, independent of the rails */
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_metalio_power_rail_discharge_cb_t s_default_discharge[ESP_METALIO_POWER_RAIL_NUM];
static void *s_default_discharge_ctx[ESP_METALIO_POWER_RAIL_NUM];

static void init_mutexes(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_rail_mutex == NULL) {
        s_rail_mutex = xSemaphoreCreateMutexStatic(&s_rail_mutex_storage);
        s_reset_mutex = xSemaphoreCreateMutexStatic(&s_reset_mutex_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
}

static void rail_lock(void)
{
    init_mutexes();
    xSemaphoreTake(s_rail_mutex, portMAX_DELAY);
}

static void rail_unlock(void)
{
    xSemaphoreGive(s_rail_mutex);
}

static bool valid_rail(esp_metalio_power_rail_t rail)
{
    return (rail >= 0) && (rail < ESP_METALIO_POWER_RAIL_NUM);
}

/* Latch first, then direction, so the pin never drives a stale level. */
static esp_err_t drive(void *tca, uint8_t pin, bool level)
{
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(pin);
    esp_err_t ret = esp_metalio_io_expander_write_outputs(tca, bit, level ? bit : 0);
    if (ret == ESP_OK) {
        ret = esp_metalio_io_expander_set_direction(tca, bit, 0);
    }
    return ret;
}

/* Called with the rail mutex held. The io_expander defaults drive P14 high at boot (stock epd_board init) and
 * nothing power-cycles it then: if it is driven high on first use, it carries one implicit boot reference. */
static esp_err_t ensure_state(rail_t *r, void **tca_out)
{
    void *tca = esp_metalio_io_expander_get_instance();
    if (tca == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!r->state_known) {
        esp_metalio_io_expander_state_t state = {0};
        const esp_err_t ret = esp_metalio_io_expander_get_state(tca, &state);
        if (ret != ESP_OK) {
            return ret;
        }
        const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(r->pin);
        if (!(state.direction & bit) && (state.output & bit)) {
            r->boot_ref = true;
            r->refs = 1;
            ESP_LOGI(TAG, "P%d%d already on at boot: boot reference taken", r->pin >> 3, r->pin & 7);
        }
        r->state_known = true;
    }
    *tca_out = tca;
    return ESP_OK;
}

static void wait_min_off(const rail_t *r, uint32_t min_off_ms)
{
    if (r->off_since_us == 0) {
        return; /* Unknown (boot): the stock firmware does not wait either */
    }
    const int64_t elapsed_ms = (esp_timer_get_time() - r->off_since_us) / 1000;
    if (elapsed_ms < (int64_t)min_off_ms) {
        vTaskDelay(pdMS_TO_TICKS((uint32_t)(min_off_ms - elapsed_ms)));
    }
}

static esp_err_t switch_on(void *tca, rail_t *r)
{
    wait_min_off(r, ESP_METALIO_POWER_RAIL_MIN_OFF_MS);
    r->off_pending = false;
    const esp_err_t ret = drive(tca, r->pin, true);
    r->on_pending = (ret != ESP_OK) && (r->refs > 0);
    if (ret == ESP_OK) {
        /* Settle inside the mutex: a concurrent acquirer returns only once the rail is up. */
        vTaskDelay(pdMS_TO_TICKS(ESP_METALIO_POWER_RAIL_SETTLE_MS));
        ESP_LOGI(TAG, "P%d%d rail on", r->pin >> 3, r->pin & 7);
    }
    return ret;
}

/* Retries once; on failure the next release retries. */
static esp_err_t switch_off(void *tca, rail_t *r)
{
    esp_err_t ret = drive(tca, r->pin, false);
    if (ret != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(10));
        ret = drive(tca, r->pin, false);
    }
    r->off_pending = (ret != ESP_OK);
    if (ret == ESP_OK) {
        r->on_pending = false;
        r->kept_on = false;
        r->off_since_us = esp_timer_get_time();
        ESP_LOGI(TAG, "P%d%d rail off", r->pin >> 3, r->pin & 7);
    } else {
        /* The latch may already be low (latch written, direction write failed): level unknown, so the next
         * acquire (or keep_awake release) drives it high again. */
        r->kept_on = false;
        ESP_LOGE(TAG, "P%d%d rail off failed: %s", r->pin >> 3, r->pin & 7, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_metalio_power_rail_acquire(esp_metalio_power_rail_t rail)
{
    if (!valid_rail(rail)) {
        return ESP_ERR_INVALID_ARG;
    }
    rail_t *r = &s_rails[rail];
    void *tca = NULL;
    rail_lock();
    esp_err_t ret = ensure_state(r, &tca);
    if ((ret == ESP_OK) && (((r->refs == 0) && !r->kept_on) || r->on_pending)) {
        ret = switch_on(tca, r);
    }
    if (ret == ESP_OK) {
        r->refs++;
        r->kept_on = false;
    }
    rail_unlock();
    return ret;
}

static esp_err_t drop_ref_locked(rail_t *r, void *tca)
{
    if (--r->refs == 0) {
        if (r->keep_awake) {
            esp_err_t ret = ESP_OK;
            if (r->on_pending || r->off_pending) {
                /* An earlier switch failed, the level is unknown: drive it high again. */
                ret = switch_on(tca, r);
            }
            r->kept_on = (ret == ESP_OK);
            r->on_pending = false; /* refs == 0: the next acquire switches on when !kept_on */
            ESP_LOGI(TAG, "P%d%d: no reference left, kept on (TPS65185 supply; off only for deep sleep)%s",
                     r->pin >> 3, r->pin & 7, (ret == ESP_OK) ? "" : " - switch-on FAILED");
            return ret;
        }
        return switch_off(tca, r);
    }
    return ESP_OK;
}

esp_err_t esp_metalio_power_rail_release(esp_metalio_power_rail_t rail)
{
    if (!valid_rail(rail)) {
        return ESP_ERR_INVALID_ARG;
    }
    rail_t *r = &s_rails[rail];
    void *tca = NULL;
    rail_lock();
    esp_err_t ret = ensure_state(r, &tca);
    if (ret == ESP_OK) {
        const uint32_t own_refs = r->refs - (r->boot_ref ? 1 : 0);
        if (own_refs == 0) {
            ret = (r->off_pending && !r->keep_awake) ? switch_off(tca, r) : ESP_ERR_INVALID_STATE;
        } else {
            ret = drop_ref_locked(r, tca);
        }
    }
    rail_unlock();
    return ret;
}

esp_err_t esp_metalio_power_rail_drop_boot_ref(esp_metalio_power_rail_t rail)
{
    if (!valid_rail(rail)) {
        return ESP_ERR_INVALID_ARG;
    }
    rail_t *r = &s_rails[rail];
    void *tca = NULL;
    rail_lock();
    esp_err_t ret = ensure_state(r, &tca);
    if (ret == ESP_OK) {
        if (!r->boot_ref) {
            ret = ESP_ERR_INVALID_STATE;
        } else {
            r->boot_ref = false;
            ret = drop_ref_locked(r, tca);
        }
    }
    rail_unlock();
    return ret;
}

esp_err_t esp_metalio_power_rail_release_for_deep_sleep(esp_metalio_power_rail_t rail, bool *boot_ref_dropped,
                                                       bool *switched_off)
{
    if (boot_ref_dropped != NULL) {
        *boot_ref_dropped = false;
    }
    if (switched_off != NULL) {
        *switched_off = false;
    }
    if (!valid_rail(rail)) {
        return ESP_ERR_INVALID_ARG;
    }
    rail_t *r = &s_rails[rail];
    void *tca = NULL;
    rail_lock();
    esp_err_t ret = ensure_state(r, &tca);
    if (ret == ESP_OK) {
        if (r->boot_ref) {
            r->boot_ref = false;
            r->refs--;
            if (boot_ref_dropped != NULL) {
                *boot_ref_dropped = true;
            }
        }
        if (r->refs == 0) {
            /* Called with the panel parked: the keep_awake reason is gone. */
            ret = switch_off(tca, r);
            if ((ret == ESP_OK) && (switched_off != NULL)) {
                *switched_off = true;
            }
        }
    }
    rail_unlock();
    return ret;
}

esp_err_t esp_metalio_power_rail_cycle(esp_metalio_power_rail_t rail, uint32_t low_ms,
                                       esp_metalio_power_rail_discharge_cb_t discharge_cb, void *user_ctx)
{
    if (!valid_rail(rail)) {
        return ESP_ERR_INVALID_ARG;
    }
    rail_t *r = &s_rails[rail];
    void *tca = NULL;
    /* Lock order: panel (refresh) -> rail -> I2C bus. No TPS65185 power-up while P14 is off (stock
     * EpdFlashGuard). */
    esp_err_t block_ret = esp_metalio_panel_block_refresh(true);
    if (block_ret != ESP_OK) {
        return block_ret;
    }
    rail_lock();
    esp_err_t ret = ensure_state(r, &tca);
    if ((ret == ESP_OK) && ((r->refs != 1) || r->boot_ref)) {
        /* The caller must be the only holder (drop the boot reference first). */
        ret = ESP_ERR_INVALID_STATE;
    }
    if (ret == ESP_OK) {
        ret = switch_off(tca, r);
    }
    if (ret == ESP_OK) {
        if (discharge_cb == NULL) {
            discharge_cb = s_default_discharge[rail];
            user_ctx = s_default_discharge_ctx[rail];
        }
        if (discharge_cb != NULL) {
            discharge_cb(user_ctx);
        }
        wait_min_off(r, (low_ms > ESP_METALIO_POWER_RAIL_MIN_OFF_MS) ? low_ms : ESP_METALIO_POWER_RAIL_MIN_OFF_MS);
        /* Turn it back on even if the callback took longer; the caller still holds its reference. */
        ret = switch_on(tca, r);
        if (ret != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            ret = switch_on(tca, r);
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "P%d%d back on FAILED (%s): the panel's TPS65185 has no supply until an acquire retries it",
                     r->pin >> 3, r->pin & 7, esp_err_to_name(ret));
        }
    }
    rail_unlock();
    (void)esp_metalio_panel_block_refresh(false);
    ESP_LOGI(TAG, "P%d%d rail cycle: %s", r->pin >> 3, r->pin & 7, esp_err_to_name(ret));
    return ret;
}

void esp_metalio_discharge_none(void *user_ctx)
{
    (void)user_ctx;
}

esp_err_t esp_metalio_power_rail_set_default_discharge(esp_metalio_power_rail_t rail,
                                                       esp_metalio_power_rail_discharge_cb_t discharge_cb,
                                                       void *user_ctx)
{
    if (!valid_rail(rail)) {
        return ESP_ERR_INVALID_ARG;
    }
    rail_lock();
    s_default_discharge[rail] = discharge_cb;
    s_default_discharge_ctx[rail] = user_ctx;
    rail_unlock();
    return ESP_OK;
}

esp_err_t esp_metalio_power_rail_is_on(esp_metalio_power_rail_t rail, bool *on)
{
    if (!valid_rail(rail) || (on == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    void *tca = NULL;
    rail_lock();
    const rail_t *r = &s_rails[rail];
    const esp_err_t ret = ensure_state(&s_rails[rail], &tca);
    *on = (r->kept_on || (r->refs > 0)) && !r->on_pending && !r->off_pending;
    rail_unlock();
    return ret;
}

esp_err_t esp_metalio_power_rail_get_refs(esp_metalio_power_rail_t rail, uint32_t *refs)
{
    if (!valid_rail(rail) || (refs == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    void *tca = NULL;
    rail_lock();
    const esp_err_t ret = ensure_state(&s_rails[rail], &tca);
    *refs = s_rails[rail].refs;
    rail_unlock();
    return ret;
}

esp_err_t esp_metalio_board_pulse_shared_reset(void)
{
    void *tca = esp_metalio_io_expander_get_instance();
    if (tca == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    init_mutexes();
    xSemaphoreTake(s_reset_mutex, portMAX_DELAY);
    esp_err_t ret = drive(tca, ESP_METALIO_IO_EXPANDER_P12, false);
    vTaskDelay(pdMS_TO_TICKS(10));
    /* Release even if pulling low failed. */
    const esp_err_t high_ret = drive(tca, ESP_METALIO_IO_EXPANDER_P12, true);
    vTaskDelay(pdMS_TO_TICKS(300));
    xSemaphoreGive(s_reset_mutex);
    if (ret == ESP_OK) {
        ret = high_ret;
    }
    ESP_LOGI(TAG, "Shared reset (P12) pulse: %s", esp_err_to_name(ret));
    return ret;
}
