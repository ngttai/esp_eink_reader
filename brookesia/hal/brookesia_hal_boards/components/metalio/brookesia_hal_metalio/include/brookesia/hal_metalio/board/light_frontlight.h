/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Two-channel front light (Board Manager device `frontlight`): GPIO6 cool, GPIO7 warm, YX6016N EN/PWM.
 *
 * The LEDC timer and channels belong to the standard `ledc_ctrl` devices `frontlight_cool` / `frontlight_warm`
 * (declared as dependencies); this module only writes their duty. Curve as the stock firmware (frontlight.cc):
 * duty = full * brightness% * max_output_permille / 1000; mix cool = min(100, 2 * (100 - warmth)),
 * warm = min(100, 2 * warmth). Brightness changes ramp one step every `ramp_step_ms`.
 *
 * The standard `display::BacklightIface` ("MetalioFrontlight" device, board_devices_light.cpp) maps to
 * set_brightness / get_brightness / set_on / is_on; warmth is only reachable through this API.
 * All functions are thread safe and may block for a short time (own mutex; no I2C).
 */

/** @brief One LEDC channel, resolved from a `ledc_ctrl` device. */
typedef struct {
    ledc_mode_t speed_mode;
    ledc_channel_t channel;
    uint8_t duty_resolution_bits; /*!< Timer resolution of the channel */
    gpio_num_t gpio_num;          /*!< Output pin (held low across deep sleep on request) */
} esp_metalio_frontlight_channel_t;

/** @brief Parameters of the `frontlight` device, converted from the generated Board Manager config. */
typedef struct {
    esp_metalio_frontlight_channel_t cool;
    esp_metalio_frontlight_channel_t warm;
    uint16_t max_output_permille; /*!< Duty at brightness 100, 1..1000 (stock: 100 = 10 %) */
    uint8_t ramp_step_ms;         /*!< Ramp step period; 0 applies changes at once */
    uint8_t default_warmth;       /*!< Warmth at init, 0..100 */
} esp_metalio_frontlight_config_t;

/** @brief Start dark (brightness 0, light "on"), with `default_warmth`. Singleton. */
esp_err_t esp_metalio_frontlight_init(const esp_metalio_frontlight_config_t *config, void **device_handle);

/** @brief Drive both channels to 0 and stop the ramp; the LEDC channels are released by their own devices. */
esp_err_t esp_metalio_frontlight_deinit(void *device_handle);

/** @brief Set brightness (0..100, ramped) and warmth (0 cool .. 100 warm, at once). Does not change on/off. */
esp_err_t esp_metalio_frontlight_set(uint8_t brightness, uint8_t warmth);

/** @brief Set brightness 0..100 (ramped); values above 100 are clamped. */
esp_err_t esp_metalio_frontlight_set_brightness(uint8_t brightness);

/** @brief Set warmth 0..100 (applied at once). */
esp_err_t esp_metalio_frontlight_set_warmth(uint8_t warmth);

/** @brief Gate the output: off ramps to 0 and keeps the brightness setting; on ramps back. */
esp_err_t esp_metalio_frontlight_set_on(bool on);

/** @brief Current settings (brightness is the target, not the ramp position). */
esp_err_t esp_metalio_frontlight_get(uint8_t *brightness, uint8_t *warmth, bool *on);

/**
 * @brief Before sleep: stop the ramp and drive both pins low at once (stock Frontlight::ForceAllLow); settings
 *        are kept.
 *
 * @param[in] hold true also latches GPIO6/7 low with gpio_hold_en() (deep sleep; the stock firmware does not hold
 *                 them, board_boot releases the holds at boot). Undo with esp_metalio_frontlight_resume().
 */
esp_err_t esp_metalio_frontlight_prepare_sleep(bool hold);

/** @brief After wake-up: release the holds and restore the output of the current settings. */
esp_err_t esp_metalio_frontlight_resume(void);

#ifdef __cplusplus
}
#endif
