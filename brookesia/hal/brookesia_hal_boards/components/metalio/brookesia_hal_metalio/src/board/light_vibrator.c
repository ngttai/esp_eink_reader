/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Vibration motor on TCA9555 P03. Behaviour after the stock firmware input/metalio_vibe.cc (pulse, continuous)
 * and the BT power reset discharge (POWER_DISCHARGE_MOTOR_PULSE_MS), Metalio-E-INK4-Plus v2.0.83 (MIT), rewritten.
 */
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "brookesia/hal_metalio/board/light_vibrator.h"
#include "io_expander_private.h"

static const char *TAG = "metalio_vibrator";

#define WRITE_ATTEMPTS (5)        /* Per P03 write in task context */
#define WRITE_RETRY_DELAY_MS (10)
#define OFF_TIMER_RETRIES (20)    /* Pulse end: one attempt per timer shot */
#define OFF_TIMER_RETRY_MS (20)

typedef struct {
    bool initialized;
    bool continuous;
    bool pulse_active;
    bool discharging;
    bool driven;           /* Last level written successfully (or attempted on) */
    uint8_t off_retries;
    int64_t pulse_end_us;  /* esp_timer time the current pulse ends (a retry shot may fire earlier) */
    esp_metalio_vibrator_config_t config;
} vibrator_t;

static vibrator_t s_vib = {
    .config = {
        .tca_pin = ESP_METALIO_IO_EXPANDER_P03,
        .pulse_ms = 50,
        .discharge_ms = ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS,
    },
};
static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_pulse_timer; /* Created once, never deleted */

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

/* Latch first, then output, as every TCA pin owner. One attempt. */
static esp_err_t write_once(void *tca, bool level)
{
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(s_vib.config.tca_pin);
    esp_err_t ret = esp_metalio_io_expander_write_outputs(tca, bit, level ? bit : 0);
    if (ret == ESP_OK) {
        ret = esp_metalio_io_expander_set_direction(tca, bit, 0);
    }
    return ret;
}

/* Called with the mutex held, from a task (may sleep between attempts). */
static esp_err_t write_retry(void *tca, bool level)
{
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    for (int i = 0; (tca != NULL) && (i < WRITE_ATTEMPTS); ++i) {
        ret = write_once(tca, level);
        if (ret == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(WRITE_RETRY_DELAY_MS));
    }
    if (ret == ESP_OK) {
        s_vib.driven = level;
    } else {
        ESP_LOGE(TAG, "P03=%d failed: %s", level, esp_err_to_name(ret));
        if (level) {
            s_vib.driven = true; /* State unknown: make the next stop write again */
        }
    }
    return ret;
}

static void stop_timer_locked(void)
{
    if (s_pulse_timer != NULL) {
        (void)esp_timer_stop(s_pulse_timer);
    }
    s_vib.pulse_active = false;
    s_vib.off_retries = 0;
}

/* esp_timer task: never blocks other timers. The mutex is only tried (a task may hold it across its P03 retries)
 * and one write is done per shot; if either fails the timer is re-armed after OFF_TIMER_RETRY_MS. */
static void pulse_end_cb(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_mutex, 0) != pdTRUE) {
        (void)esp_timer_start_once(s_pulse_timer, OFF_TIMER_RETRY_MS * 1000ULL);
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (s_vib.pulse_active && (now < s_vib.pulse_end_us)) {
        /* Early shot (a retry armed while a new pulse was being started): wait for the real end. */
        (void)esp_timer_stop(s_pulse_timer);
        (void)esp_timer_start_once(s_pulse_timer, (uint64_t)(s_vib.pulse_end_us - now));
    } else if (s_vib.pulse_active && !s_vib.continuous && !s_vib.discharging) {
        const esp_err_t ret = write_once(esp_metalio_io_expander_get_instance(), false);
        if (ret == ESP_OK) {
            s_vib.driven = false;
            s_vib.pulse_active = false;
            s_vib.off_retries = 0;
        } else if (++s_vib.off_retries < OFF_TIMER_RETRIES) {
            (void)esp_timer_start_once(s_pulse_timer, OFF_TIMER_RETRY_MS * 1000ULL);
        } else {
            ESP_LOGE(TAG, "pulse end: P03 stays on (%s)", esp_err_to_name(ret));
            s_vib.pulse_active = false;
            s_vib.off_retries = 0;
        }
    }
    unlock();
}

esp_err_t esp_metalio_vibrator_init(const esp_metalio_vibrator_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL) || (config->tca_pin >= ESP_METALIO_IO_EXPANDER_PIN_NUM) ||
            (config->pulse_ms == 0) || (config->pulse_ms > ESP_METALIO_VIBRATOR_MAX_PULSE_MS)) {
        return ESP_ERR_INVALID_ARG;
    }
    void *tca = esp_metalio_io_expander_get_instance();
    if (tca == NULL) {
        return ESP_ERR_INVALID_STATE; /* Declare depends_on: [io_expander] */
    }
    lock();
    if (s_vib.initialized) {
        const bool same = (s_vib.config.tca_pin == config->tca_pin) && (s_vib.config.pulse_ms == config->pulse_ms) &&
                          (s_vib.config.discharge_ms == config->discharge_ms);
        unlock();
        if (!same) {
            return ESP_ERR_INVALID_STATE;
        }
        *device_handle = &s_vib;
        return ESP_OK;
    }
    esp_err_t ret = ESP_OK;
    if (s_pulse_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = pulse_end_cb,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "vib_pulse",
            .skip_unhandled_events = true,
        };
        ret = esp_timer_create(&args, &s_pulse_timer);
    }
    if (ret == ESP_OK) {
        if (s_vib.discharging) {
            /* A BT reset discharge is running on P03: keep its pin and time, it switches P03 off itself. */
            s_vib.config.pulse_ms = config->pulse_ms;
            ESP_LOGW(TAG, "init during discharge: P03 left to the discharge");
        } else {
            s_vib.config = *config;
            ret = write_retry(tca, false);
        }
    }
    s_vib.initialized = (ret == ESP_OK);
    unlock();
    if (ret != ESP_OK) {
        return ret;
    }
    /* Also registered before app_main (board_devices_light.cpp); idempotent. Rail mutex only, short. */
    (void)esp_metalio_power_rail_set_default_discharge(ESP_METALIO_POWER_RAIL_P14, esp_metalio_vibrator_discharge,
                                                       NULL);
    ESP_LOGI(TAG, "motor on TCA P%d%d, pulse %u ms, discharge %u ms", config->tca_pin >> 3, config->tca_pin & 7,
             (unsigned)config->pulse_ms, (unsigned)config->discharge_ms);
    *device_handle = &s_vib;
    return ESP_OK;
}

esp_err_t esp_metalio_vibrator_deinit(void *device_handle)
{
    if (device_handle != &s_vib) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    stop_timer_locked();
    s_vib.continuous = false;
    esp_err_t ret = ESP_OK;
    if (!s_vib.discharging) {
        ret = write_retry(esp_metalio_io_expander_get_instance(), false);
    }
    s_vib.initialized = false;
    unlock();
    if (ret != ESP_OK) {
        /* Board Manager must still drop the device; write_retry() already logged the error. */
        ESP_LOGW(TAG, "deinit: P03 off failed: %s", esp_err_to_name(ret));
    }
    return ESP_OK;
}

esp_err_t esp_metalio_vibrator_pulse(uint32_t ms)
{
    if (ms > ESP_METALIO_VIBRATOR_MAX_PULSE_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (!s_vib.initialized || s_vib.discharging) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (ms == 0) {
        ms = s_vib.config.pulse_ms;
    }
    stop_timer_locked();
    s_vib.continuous = false;
    esp_err_t ret = write_retry(esp_metalio_io_expander_get_instance(), true);
    if (ret == ESP_OK) {
        s_vib.pulse_active = true;
        s_vib.pulse_end_us = esp_timer_get_time() + (int64_t)ms * 1000LL;
        /* A retry shot armed by pulse_end_cb (mutex busy) may be pending: stop it right before starting. */
        (void)esp_timer_stop(s_pulse_timer);
        ret = esp_timer_start_once(s_pulse_timer, (uint64_t)ms * 1000ULL);
        if (ret == ESP_ERR_INVALID_STATE) {
            (void)esp_timer_stop(s_pulse_timer);
            ret = esp_timer_start_once(s_pulse_timer, (uint64_t)ms * 1000ULL);
        }
    }
    if (ret != ESP_OK) {
        s_vib.pulse_active = false;
        (void)write_retry(esp_metalio_io_expander_get_instance(), false);
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_vibrator_set(bool on)
{
    lock();
    if (!s_vib.initialized || s_vib.discharging) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    stop_timer_locked();
    s_vib.continuous = on;
    const esp_err_t ret = write_retry(esp_metalio_io_expander_get_instance(), on);
    if ((ret != ESP_OK) && on) {
        s_vib.continuous = false;
        (void)write_retry(esp_metalio_io_expander_get_instance(), false);
    }
    unlock();
    return ret;
}

bool esp_metalio_vibrator_is_on(void)
{
    lock();
    const bool on = s_vib.driven;
    unlock();
    return on;
}

void esp_metalio_vibrator_discharge(void *user_ctx)
{
    (void)user_ctx;
    void *tca = esp_metalio_io_expander_get_instance();
    if (tca == NULL) {
        ESP_LOGW(TAG, "discharge skipped: no io_expander");
        return;
    }
    lock();
    stop_timer_locked();
    s_vib.continuous = false;
    s_vib.discharging = true;
    const esp_err_t on_ret = write_retry(tca, true);
    const uint32_t discharge_ms = s_vib.config.discharge_ms;
    unlock();
    /* The mutex is not held while waiting: pulse/set calls return ESP_ERR_INVALID_STATE meanwhile. */
    if (on_ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(discharge_ms));
    }
    lock();
    esp_err_t off_ret = ESP_FAIL;
    /* The motor must not stay on: keep retrying (bounded) beyond the normal attempts. */
    for (int i = 0; (i < 4) && (off_ret != ESP_OK); ++i) {
        off_ret = write_retry(tca, false);
    }
    s_vib.discharging = false;
    unlock();
    ESP_LOGI(TAG, "discharge %u ms: on %s, off %s", (unsigned)discharge_ms, esp_err_to_name(on_ret),
             esp_err_to_name(off_ret));
}

esp_err_t esp_metalio_vibrator_prepare_sleep(void)
{
    void *tca = esp_metalio_io_expander_get_instance();
    if (tca == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    stop_timer_locked();
    s_vib.continuous = false;
    esp_err_t ret = ESP_OK;
    if (s_vib.discharging) {
        /* The running discharge switches P03 off (latch 0, output) when it ends. */
        ESP_LOGW(TAG, "prepare sleep during discharge: P03 left to the discharge");
    } else {
        ret = write_retry(tca, false); /* Latch 0, then output */
    }
    unlock();
    return ret;
}
