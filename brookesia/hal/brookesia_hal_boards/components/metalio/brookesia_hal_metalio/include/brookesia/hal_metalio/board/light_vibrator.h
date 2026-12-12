/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Vibration motor on TCA9555 P03, active high (Board Manager device `vibrator`, owner of P03).
 *
 * Full drive only (the stock soft-PWM intensities 1..2 toggle P03 over I2C every few milliseconds; not done here).
 * Every P03 write is retried on a bus error (stock: the shared bus can time out during EPD power-up), so the motor
 * is not left running. Functions take the module mutex briefly and the I2C bus through the io_expander API; do not
 * call them while holding esp_metalio_i2c_bus_lock().
 */

/** @brief Longest pulse accepted by esp_metalio_vibrator_pulse(). */
#define ESP_METALIO_VIBRATOR_MAX_PULSE_MS (5000)

/** @brief Parameters of the `vibrator` device. */
typedef struct {
    uint8_t tca_pin;      /*!< io_expander pin, ESP_METALIO_IO_EXPANDER_P03 */
    uint16_t pulse_ms;    /*!< Default pulse for esp_metalio_vibrator_pulse(0) (stock VIBRATION_MOTOR_PULSE_MS 50) */
    uint16_t discharge_ms;/*!< Motor on time of the BT power reset discharge (ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS) */
} esp_metalio_vibrator_config_t;

/**
 * @brief Drive P03 low (latch, then output), register the P14 default discharge. Needs `io_expander`. Singleton.
 */
esp_err_t esp_metalio_vibrator_init(const esp_metalio_vibrator_config_t *config, void **device_handle);

/** @brief Stop the motor; the discharge stays registered (it works without this device). */
esp_err_t esp_metalio_vibrator_deinit(void *device_handle);

/**
 * @brief Run the motor for `ms` milliseconds (0: default pulse), returns at once; an esp_timer switches it off.
 *
 * A new pulse restarts the timer. @return ESP_OK, ESP_ERR_INVALID_ARG (> ESP_METALIO_VIBRATOR_MAX_PULSE_MS),
 *         ESP_ERR_INVALID_STATE (not initialized, or a BT reset discharge is running), or a bus error.
 */
esp_err_t esp_metalio_vibrator_pulse(uint32_t ms);

/** @brief Continuous on / off (cancels a pulse). ESP_ERR_INVALID_STATE during a discharge. */
esp_err_t esp_metalio_vibrator_set(bool on);

/** @brief true while the motor is driven (pulse, continuous or discharge). */
bool esp_metalio_vibrator_is_on(void);

/**
 * @brief Discharge for the P14 power cycle (esp_metalio_discharge_fn_t): P03 high for the discharge time
 *        (default ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS, 3000 ms), then low.
 *
 * Registered with esp_metalio_power_rail_set_default_discharge() by the board before app_main and again by the
 * device init. Runs in the caller's task while the rail mutex is held: blocks for the discharge time, never calls
 * esp_metalio_power_rail_* or the panel, retries P03 writes on a bus error. Uses the io_expander directly, so it
 * works whether or not the `vibrator` device is initialized (does nothing without io_expander).
 */
void esp_metalio_vibrator_discharge(void *user_ctx);

/** @brief Before sleep: stop the motor and mask P03 (latch 0, output); during a discharge P03 is left to it (it ends
 *         with P03 = 0). */
esp_err_t esp_metalio_vibrator_prepare_sleep(void);

#ifdef __cplusplus
}
#endif
