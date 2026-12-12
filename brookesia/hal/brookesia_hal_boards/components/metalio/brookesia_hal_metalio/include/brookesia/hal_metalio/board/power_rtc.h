/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief PCF8563 real-time clock on I2C1 (Board Manager device `rtc`, `depends_on: [io_expander]`).
 *
 * The INT output (open drain, active low at the chip; P16 reads it active HIGH on the user's unit, HW 2026-11-28) reaches TCA9555 P16, an input owned by power. The driver subscribes
 * to the io_expander INT line; when P16 changes it reads and clears the alarm/timer flags and calls the callback
 * set with esp_metalio_rtc_set_callback(). The first dispatch after init also handles a flag left from before
 * (for example the alarm that woke the chip from deep sleep).
 *
 * Times are UTC-agnostic `struct tm` fields (tm_year since 1900, tm_mon 0..11); the chip stores 2000..2199.
 */

/** @brief Default seven-bit address. */
#define ESP_METALIO_RTC_I2C_ADDR (0x51)

/** @brief Flags passed to the callback. */
#define ESP_METALIO_RTC_FLAG_ALARM (1U << 0) /*!< Alarm flag AF was set */
#define ESP_METALIO_RTC_FLAG_TIMER (1U << 1) /*!< Countdown timer flag TF was set */

/** @brief Longest countdown, in seconds (255 minutes at 1/60 Hz). */
#define ESP_METALIO_RTC_TIMER_MAX_S (255U * 60U)

/**
 * @brief Alarm/timer callback. Runs in the io_expander INT task: keep it short, do not block (see
 *        esp_metalio_io_expander_int_cb_t).
 */
typedef void (*esp_metalio_rtc_cb_t)(uint32_t flags, void *user_ctx);

/** @brief Device parameters, converted from the generated Board Manager config. */
typedef struct {
    uint8_t i2c_addr;      /*!< Seven-bit address, 0 selects ESP_METALIO_RTC_I2C_ADDR */
    uint32_t frequency_hz; /*!< I2C clock, 0 selects the bus default (100 kHz) */
    uint8_t int_pin;       /*!< TCA9555 pin of INT (ESP_METALIO_IO_EXPANDER_P16) */
} esp_metalio_rtc_config_t;

/**
 * @brief Probe the chip and subscribe to the INT line. Does not change the time nor a pending alarm. Singleton.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized, no io_expander), or a bus
 *         error.
 */
esp_err_t esp_metalio_rtc_init(const esp_metalio_rtc_config_t *config, void **device_handle);

/** @brief Unsubscribe from the INT line; alarms stay armed in the chip. */
esp_err_t esp_metalio_rtc_deinit(void *device_handle);

/**
 * @brief Read the time.
 *
 * @param[out] time Receives the time (tm_wday from the chip, tm_yday/tm_isdst left 0).
 * @param[out] valid Optional: false when the VL flag is set (oscillator stopped, time not reliable).
 */
esp_err_t esp_metalio_rtc_get_time(void *device_handle, struct tm *time, bool *valid);

/** @brief Write the time (clears VL). Year 2000..2199. */
esp_err_t esp_metalio_rtc_set_time(void *device_handle, const struct tm *time);

/**
 * @brief Start the countdown timer: INT goes low after `seconds`.
 *
 * 1..255 s use the 1 Hz source (first period may be short by up to 1 s); longer values use 1/60 Hz and are rounded
 * up to whole minutes, up to ESP_METALIO_RTC_TIMER_MAX_S. 0 stops the timer. Clears TF, sets TIE (INT level mode).
 */
esp_err_t esp_metalio_rtc_start_timer(void *device_handle, uint32_t seconds);

/**
 * @brief Set the alarm to `time` (minute, hour, day of month match; weekday ignored) and enable its interrupt.
 *        The chip has a one-minute resolution; seconds are ignored.
 */
esp_err_t esp_metalio_rtc_set_alarm(void *device_handle, const struct tm *time);

/** @brief Disable alarm and timer, their interrupts, and clear both flags (INT released). */
esp_err_t esp_metalio_rtc_cancel(void *device_handle);

/** @brief Read the flags (ESP_METALIO_RTC_FLAG_*) without clearing them. */
esp_err_t esp_metalio_rtc_get_flags(void *device_handle, uint32_t *flags);

/** @brief Set (or clear with NULL) the callback. */
esp_err_t esp_metalio_rtc_set_callback(void *device_handle, esp_metalio_rtc_cb_t cb, void *user_ctx);

#ifdef __cplusplus
}
#endif
