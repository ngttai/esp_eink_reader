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
 * @brief Low-battery protection, as the stock firmware (cx25601n.cc charger_vreg_task + BatteryShutdownTask,
 *        v2.0.83).
 *
 * Runs in a task started by the `charger` device when `battery_guard` is enabled in its YAML config, and needs
 * the `fuel_gauge` device (both have `init_skip`: the application initializes them). Every 10 s (2 s once the
 * cell is within 300 mV of the threshold) it reads the gauge. When the cell is low (2500 mV <= V <= `low_mv`,
 * stock 3100, one reading) or the voltage-curve level is 0 % on 3 readings in a row (stock filters the level, so
 * one dip under load does not count), and there is no input power (charger VBUS_STAT == 0, CHG_STAT not
 * charging, gauge current <= +5 mA, all as the stock firmware; an unreadable charger or gauge counts as input
 * power), it:
 *  1. calls the callbacks with ESP_METALIO_BATTERY_GUARD_EVENT_PENDING: the application should draw the
 *     "battery low" screen (the e-paper keeps it), save its state, close files and unmount the SD card, from
 *     its own task (the callback runs on the guard task), then call esp_metalio_battery_guard_notice_done();
 *  2. waits until esp_metalio_battery_guard_notice_done() or `notice_ms`, whichever comes first;
 *  3. checks the input power again: if a charger was plugged meanwhile, it calls the callbacks with
 *     ESP_METALIO_BATTERY_GUARD_EVENT_CANCELLED and keeps running;
 *  4. otherwise switches the amplifier, front light and motor off, parks the panel and cuts the battery
 *     (charger REG0x18 = 0x01, BATFET shutdown), then sends the P13 power-off pulses (stock RequestPowerOff(),
 *     also when the cut was refused). This takes the power mutex: it waits for a light/deep sleep call.
 * It fires once; it re-arms when the level is above 0 % and the voltage above `low_mv` + 100 mV.
 *
 * The guard does not run while the chip sleeps: check the battery before a long light/deep sleep.
 * After the cut, plugging a charger does not start the board (measured 2026-11-28): hold POWER for ~2 s.
 * Nothing is stored for the next boot: save a flag in the PENDING callback if the application needs one.
 */

/** @brief Why the guard fires. */
typedef enum {
    ESP_METALIO_BATTERY_GUARD_REASON_LOW_VOLTAGE = 0, /*!< Voltage <= low_mv (takes precedence, as stock) */
    ESP_METALIO_BATTERY_GUARD_REASON_EMPTY,           /*!< Voltage-curve level 0 % */
} esp_metalio_battery_guard_reason_t;

/** @brief Callback event. */
typedef enum {
    ESP_METALIO_BATTERY_GUARD_EVENT_PENDING = 0, /*!< The battery is cut after notice_ms (or notice_done()) */
    ESP_METALIO_BATTERY_GUARD_EVENT_CANCELLED,   /*!< Input power appeared during the notice, or a dry run */
} esp_metalio_battery_guard_event_t;

/** @brief Callback argument. */
typedef struct {
    esp_metalio_battery_guard_event_t event;
    esp_metalio_battery_guard_reason_t reason;
    uint16_t voltage_mv;  /*!< Gauge voltage */
    uint8_t level_pct;    /*!< Voltage-curve level (esp_metalio_battery_percent_from_mv) */
    uint32_t notice_ms;   /*!< PENDING: time left before the cut */
    bool dry_run;         /*!< Test mode: the battery is never cut */
} esp_metalio_battery_guard_info_t;

/**
 * @brief Called from the guard task (4 KB stack). Keep it short or hand the work to another task; the cut waits
 *        for esp_metalio_battery_guard_notice_done() or notice_ms.
 */
typedef void (*esp_metalio_battery_guard_cb_t)(const esp_metalio_battery_guard_info_t *info, void *user_ctx);

/** @brief Maximum number of callbacks. */
#define ESP_METALIO_BATTERY_GUARD_CB_MAX (4)

/** @brief Guard parameters (from the `charger` YAML config). */
typedef struct {
    bool enabled;            /*!< Start the guard task with the charger */
    uint16_t low_mv;         /*!< Cut threshold, 0 selects 3100 mV (stock kUvBatfetShutdownMv) */
    uint32_t notice_ms;      /*!< Time given to the application before the cut, 0 selects 5000 ms */
} esp_metalio_battery_guard_config_t;

/** @brief Guard state. */
typedef struct {
    bool running;         /*!< Task started */
    bool pending;         /*!< PENDING sent, cut not done yet */
    bool tripped;         /*!< Fired; waiting to re-arm */
    bool input_power;     /*!< Last check: input power present (or charger unreadable) */
    bool dry_run;         /*!< Test mode */
    uint16_t low_mv;      /*!< Threshold in use */
    uint16_t voltage_mv;  /*!< Last gauge voltage, 0 before the first read */
    int16_t current_ma;   /*!< Last gauge current, positive while charging */
    uint8_t level_pct;    /*!< Last voltage-curve level */
} esp_metalio_battery_guard_state_t;

/** @brief Add a callback (also before the charger is initialized). ESP_ERR_NO_MEM when full. */
esp_err_t esp_metalio_battery_guard_add_callback(esp_metalio_battery_guard_cb_t cb, void *user_ctx);

/** @brief Remove a callback added with the same pair. */
esp_err_t esp_metalio_battery_guard_remove_callback(esp_metalio_battery_guard_cb_t cb, void *user_ctx);

/** @brief The application finished its PENDING work: cut now. ESP_ERR_INVALID_STATE when nothing is pending. */
esp_err_t esp_metalio_battery_guard_notice_done(void);

/** @brief Current state. ESP_ERR_INVALID_STATE when the guard is not running (state still filled). */
esp_err_t esp_metalio_battery_guard_get_state(esp_metalio_battery_guard_state_t *state);

/**
 * @brief Test only: override the threshold (0 restores the configured one) and enable a dry run (everything
 *        happens except the battery cut: CANCELLED with dry_run = true is sent instead). `ignore_input_power`
 *        (dry run only) skips the input power checks, so the path can be tried with USB plugged. Also re-arms
 *        the guard and runs a check now.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG (ignore_input_power without dry_run), ESP_ERR_INVALID_STATE (not running).
 */
esp_err_t esp_metalio_battery_guard_set_test(uint16_t low_mv, bool dry_run, bool ignore_input_power);

#ifdef __cplusplus
}
#endif
