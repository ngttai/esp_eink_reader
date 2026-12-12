/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "brookesia/hal_metalio/board/power_battery_guard.h"

/* Shared between the power_*.c files only. */

/** Charger address when the `charger` device is initialized. */
bool metalio_power_charger_get_addr(uint8_t *addr);

/** RTC handle when the `rtc` device is initialized, else NULL. */
void *metalio_power_rtc_get_handle(void);

/** TCA9555 pin of the RTC INT (valid when the `rtc` device is initialized). */
uint8_t metalio_power_rtc_int_pin(void);

/** Clear the RTC interrupt enables (AIE/TIE) so INT is released; `saved` receives them. */
esp_err_t metalio_power_rtc_mask_int(uint8_t *saved);

/** Restore the interrupt enables saved by metalio_power_rtc_mask_int(). */
esp_err_t metalio_power_rtc_unmask_int(uint8_t saved);

/** Start the low-battery guard task (no-op when disabled or already running). Called by the charger init. */
esp_err_t metalio_battery_guard_start(const esp_metalio_battery_guard_config_t *config);

/**
 * Low-battery power-off (stock BatteryShutdownTask + RequestPowerOff): amplifier, front light and motor off, panel
 * parked, BATFET shutdown when there is no input power, then the P13 pulses. Returns only while still running.
 */
esp_err_t metalio_power_off_battery(void);

/** Fuel gauge handle when the `fuel_gauge` device is initialized, else NULL. */
void *metalio_power_fuel_gauge_get_handle(void);

/** Clear the S31 light-sleep wrap flag after esp_light_sleep_start() returns (no-op without the wrap). */
void metalio_power_s31_sleep_done(void);
