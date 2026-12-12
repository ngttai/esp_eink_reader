/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Two-channel front light on the LEDC channels of the `ledc_ctrl` devices. Curve, mix and ramp follow the stock
 * firmware periph/frontlight.cc (Metalio-E-INK4-Plus v2.0.83, MIT), rewritten.
 */
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "brookesia/hal_metalio/board/light_frontlight.h"

static const char *TAG = "metalio_frontlight";

typedef struct {
    bool initialized;
    bool on;
    bool sleeping;
    bool held;
    uint8_t brightness; /* Target setting 0..100 */
    uint8_t warmth;     /* 0..100 */
    uint8_t current;    /* Ramp position actually applied */
    esp_metalio_frontlight_config_t config;
} frontlight_t;

static frontlight_t s_fl;
static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_ramp_timer; /* Created once, never deleted */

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

static uint8_t clamp100(uint8_t value)
{
    return (value > 100) ? 100 : value;
}

static esp_err_t write_duty(const esp_metalio_frontlight_channel_t *ch, uint32_t duty)
{
    esp_err_t ret = ledc_set_duty(ch->speed_mode, ch->channel, duty);
    if (ret == ESP_OK) {
        ret = ledc_update_duty(ch->speed_mode, ch->channel);
    }
    return ret;
}

/* Called with the mutex held. */
static esp_err_t apply_locked(uint8_t level)
{
    if (s_fl.sleeping) {
        return ESP_OK; /* Pins parked: settings are applied on resume */
    }
    const esp_metalio_frontlight_config_t *cfg = &s_fl.config;
    const uint32_t full_cool = (1UL << cfg->cool.duty_resolution_bits) - 1;
    const uint32_t full_warm = (1UL << cfg->warm.duty_resolution_bits) - 1;
    const uint32_t cool_mix = (2U * (100U - s_fl.warmth) > 100U) ? 100U : 2U * (100U - s_fl.warmth);
    const uint32_t warm_mix = (2U * s_fl.warmth > 100U) ? 100U : 2U * s_fl.warmth;
    /* duty = full * level% * permille / 1000 * mix% */
    const uint32_t cool = (uint32_t)(((uint64_t)full_cool * level * cfg->max_output_permille * cool_mix) / 10000000ULL);
    const uint32_t warm = (uint32_t)(((uint64_t)full_warm * level * cfg->max_output_permille * warm_mix) / 10000000ULL);
    esp_err_t ret = write_duty(&cfg->cool, cool);
    const esp_err_t warm_ret = write_duty(&cfg->warm, warm);
    return (ret == ESP_OK) ? warm_ret : ret;
}

static uint8_t target_locked(void)
{
    return s_fl.on ? s_fl.brightness : 0;
}

static void ramp_cb(void *arg)
{
    (void)arg;
    lock();
    bool done = true;
    if (s_fl.initialized && !s_fl.sleeping) {
        const uint8_t target = target_locked();
        if (s_fl.current != target) {
            s_fl.current = (s_fl.current < target) ? s_fl.current + 1 : s_fl.current - 1;
            (void)apply_locked(s_fl.current);
        }
        done = (s_fl.current == target);
    }
    if (done) {
        (void)esp_timer_stop(s_ramp_timer);
    }
    unlock();
}

/* Called with the mutex held: move towards the target, ramped when configured. */
static esp_err_t retarget_locked(void)
{
    const uint8_t target = target_locked();
    if (s_fl.sleeping || (s_fl.current == target)) {
        return ESP_OK;
    }
    if ((s_fl.config.ramp_step_ms == 0) || (s_ramp_timer == NULL)) {
        s_fl.current = target;
        return apply_locked(target);
    }
    if (!esp_timer_is_active(s_ramp_timer)) {
        return esp_timer_start_periodic(s_ramp_timer, (uint64_t)s_fl.config.ramp_step_ms * 1000ULL);
    }
    return ESP_OK;
}

static bool valid_channel(const esp_metalio_frontlight_channel_t *ch)
{
    return (ch->duty_resolution_bits >= 1) && (ch->duty_resolution_bits <= 20) && GPIO_IS_VALID_OUTPUT_GPIO(ch->gpio_num);
}

static bool same_channel(const esp_metalio_frontlight_channel_t *a, const esp_metalio_frontlight_channel_t *b)
{
    return (a->speed_mode == b->speed_mode) && (a->channel == b->channel) &&
           (a->duty_resolution_bits == b->duty_resolution_bits) && (a->gpio_num == b->gpio_num);
}

esp_err_t esp_metalio_frontlight_init(const esp_metalio_frontlight_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL) || !valid_channel(&config->cool) || !valid_channel(&config->warm) ||
            (config->cool.gpio_num == config->warm.gpio_num) || (config->max_output_permille == 0) ||
            (config->max_output_permille > 1000)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (s_fl.initialized) {
        const esp_metalio_frontlight_config_t *cur = &s_fl.config;
        const bool same = same_channel(&cur->cool, &config->cool) && same_channel(&cur->warm, &config->warm) &&
                          (cur->max_output_permille == config->max_output_permille) &&
                          (cur->ramp_step_ms == config->ramp_step_ms);
        unlock();
        if (!same) {
            return ESP_ERR_INVALID_STATE;
        }
        *device_handle = &s_fl;
        return ESP_OK;
    }
    if (s_ramp_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = ramp_cb,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "fl_ramp",
            .skip_unhandled_events = true,
        };
        const esp_err_t ret = esp_timer_create(&args, &s_ramp_timer);
        if (ret != ESP_OK) {
            unlock();
            return ret;
        }
    }
    s_fl.config = *config;
    s_fl.on = true;
    s_fl.sleeping = false;
    s_fl.held = false;
    s_fl.brightness = 0;
    s_fl.current = 0;
    s_fl.warmth = clamp100(config->default_warmth);
    const esp_err_t ret = apply_locked(0);
    s_fl.initialized = (ret == ESP_OK);
    unlock();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "init: duty write failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "cool GPIO%d ch%d, warm GPIO%d ch%d, cap %u permille, ramp %u ms", (int)config->cool.gpio_num,
             (int)config->cool.channel, (int)config->warm.gpio_num, (int)config->warm.channel,
             (unsigned)config->max_output_permille, (unsigned)config->ramp_step_ms);
    *device_handle = &s_fl;
    return ESP_OK;
}

esp_err_t esp_metalio_frontlight_deinit(void *device_handle)
{
    if (device_handle != &s_fl) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    if (s_ramp_timer != NULL) {
        (void)esp_timer_stop(s_ramp_timer);
    }
    if (s_fl.initialized) {
        if (s_fl.held) {
            (void)gpio_hold_dis(s_fl.config.cool.gpio_num);
            (void)gpio_hold_dis(s_fl.config.warm.gpio_num);
            s_fl.held = false;
        }
        s_fl.sleeping = false;
        s_fl.current = 0;
        (void)apply_locked(0);
        s_fl.initialized = false;
    }
    unlock();
    return ESP_OK;
}

esp_err_t esp_metalio_frontlight_set(uint8_t brightness, uint8_t warmth)
{
    lock();
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_fl.initialized) {
        s_fl.brightness = clamp100(brightness);
        s_fl.warmth = clamp100(warmth);
        ret = apply_locked(s_fl.current);
        const esp_err_t ramp_ret = retarget_locked();
        ret = (ret == ESP_OK) ? ramp_ret : ret;
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_frontlight_set_brightness(uint8_t brightness)
{
    lock();
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_fl.initialized) {
        s_fl.brightness = clamp100(brightness);
        ret = retarget_locked();
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_frontlight_set_warmth(uint8_t warmth)
{
    lock();
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_fl.initialized) {
        s_fl.warmth = clamp100(warmth);
        ret = apply_locked(s_fl.current);
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_frontlight_set_on(bool on)
{
    lock();
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_fl.initialized) {
        s_fl.on = on;
        ret = retarget_locked();
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_frontlight_get(uint8_t *brightness, uint8_t *warmth, bool *on)
{
    lock();
    const bool initialized = s_fl.initialized;
    if (brightness != NULL) {
        *brightness = s_fl.brightness;
    }
    if (warmth != NULL) {
        *warmth = s_fl.warmth;
    }
    if (on != NULL) {
        *on = s_fl.on;
    }
    unlock();
    return initialized ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_frontlight_prepare_sleep(bool hold)
{
    lock();
    if (!s_fl.initialized) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ramp_timer != NULL) {
        (void)esp_timer_stop(s_ramp_timer);
    }
    s_fl.current = 0;
    /* ledc_stop() keeps the pin routed to LEDC at the idle level (low); a later ledc_update_duty() restarts it. */
    esp_err_t ret = ledc_stop(s_fl.config.cool.speed_mode, s_fl.config.cool.channel, 0);
    esp_err_t step = ledc_stop(s_fl.config.warm.speed_mode, s_fl.config.warm.channel, 0);
    ret = (ret == ESP_OK) ? step : ret;
    s_fl.sleeping = true;
    if (hold && !s_fl.held) {
        step = gpio_hold_en(s_fl.config.cool.gpio_num);
        ret = (ret == ESP_OK) ? step : ret;
        step = gpio_hold_en(s_fl.config.warm.gpio_num);
        ret = (ret == ESP_OK) ? step : ret;
        s_fl.held = true;
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_frontlight_resume(void)
{
    lock();
    if (!s_fl.initialized) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_OK;
    if (s_fl.held) {
        ret = gpio_hold_dis(s_fl.config.cool.gpio_num);
        const esp_err_t step = gpio_hold_dis(s_fl.config.warm.gpio_num);
        ret = (ret == ESP_OK) ? step : ret;
        s_fl.held = false;
    }
    if (s_fl.sleeping) {
        s_fl.sleeping = false;
        s_fl.current = 0;
        const esp_err_t step = apply_locked(0); /* Restarts both channels at 0 */
        ret = (ret == ESP_OK) ? step : ret;
        const esp_err_t ramp = retarget_locked();
        ret = (ret == ESP_OK) ? ramp : ret;
    }
    unlock();
    return ret;
}
