/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "brookesia/hal_metalio/board/light_accel.h"
#include "brookesia/hal_metalio/board/light_frontlight.h"
#include "brookesia/hal_metalio/board/light_vibrator.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Light feature (front light, motor P03, SC7A20H): park its pins before sleep.
 *
 * Front light off at once (GPIO6/7 low; `hold_frontlight` also latches them with gpio_hold_en(), for deep sleep),
 * motor off and P03 masked (latch 0, output), SC7A20H INT1 released (esp_metalio_accel_release_int_line()).
 * Each step runs even if an earlier one fails (modules that are not initialized are skipped, except the INT1
 * release, which probes the chip); the first error is returned. Call from a task, not while holding the I2C bus lock.
 */
esp_err_t esp_metalio_light_prepare_sleep(bool hold_frontlight);

/**
 * @brief After wake-up: release the front light holds and restore its output. The accelerometer stays off until
 *        esp_metalio_accel_set_sampling(true) / esp_metalio_accel_enable_motion_int().
 */
esp_err_t esp_metalio_light_resume(void);

#ifdef __cplusplus
}
#endif
