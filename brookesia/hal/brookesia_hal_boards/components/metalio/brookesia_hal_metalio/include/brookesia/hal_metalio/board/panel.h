/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Board-level access to the EPD panel hardware that has no standard interface (sleep parking, VCOM,
 *        refresh guards).
 *
 * The panel driver (brookesia_hal_epdiy) registers its operations here; features call only these functions,
 * so they do not depend on the panel driver. Every function is safe before a driver registers.
 */

/** @brief Guard callback around a waveform (panel powered and scanning). */
typedef void (*esp_metalio_panel_guard_cb_t)(void *user_ctx);

/** @brief Operations a panel driver registers. */
typedef struct {
    esp_err_t (*prepare_sleep)(void);     /*!< Park the panel hardware; commits fail until resume */
    esp_err_t (*resume)(void);            /*!< Undo prepare_sleep */
    void (*apply_vcom_mv)(int vcom_mv);   /*!< Use this VCOM from the next power-up */
    void (*lock_hw)(void);                /*!< Block refreshes and panel init (waits for a running one) */
    void (*unlock_hw)(void);              /*!< Undo lock_hw, from the same task */
} esp_metalio_panel_ops_t;

/** @brief Default VCOM range and step, in millivolts (TPS65185 resolution is 10 mV). */
#define ESP_METALIO_PANEL_VCOM_MIN_MV  (1000)
#define ESP_METALIO_PANEL_VCOM_MAX_MV  (3000)
#define ESP_METALIO_PANEL_VCOM_STEP_MV (10)

/** @brief Maximum number of refresh guards. */
#define ESP_METALIO_PANEL_GUARD_MAX (4)

/**
 * @brief Register (copy) the panel driver operations, or remove them with NULL. A VCOM set earlier is applied
 *        right away.
 */
esp_err_t esp_metalio_panel_register_ops(const esp_metalio_panel_ops_t *ops);

/**
 * @brief Park the panel hardware for light/deep sleep: TPS65185 SLEEP, bus low, P05 off, P07 masked as a low
 *        output, bus pins held. The driver does it under its hardware lock (also when the panel was never
 *        initialized: then only P07 is masked); refreshes and the panel init fail until resume. Without a
 *        registered driver only P07 is masked here (through io_expander).
 */
esp_err_t esp_metalio_panel_prepare_sleep(void);

/**
 * @brief Block (true) or unblock (false) panel refreshes and the TPS65185 power-up, for example while P14 is off
 *        (stock EpdFlashGuard during the BT reset). Waits for a running refresh. No-op without a panel driver.
 *
 * Block and unblock from the same task, not nested. A second task that blocks waits up to 10 s for the first
 * one, then gets ESP_ERR_TIMEOUT. Unblocking from another task returns ESP_ERR_INVALID_STATE. While blocked,
 * the same task must not call the panel or any other esp_metalio_panel_* function. Lock order: panel ->
 * power rail -> I2C bus.
 *
 * Do not delete a task while it blocks refreshes: the driver lock it holds would never be released.
 *
 * @return ESP_OK, ESP_ERR_INVALID_STATE (nested block, or unblock by a task that does not hold the block),
 *         ESP_ERR_TIMEOUT.
 */
esp_err_t esp_metalio_panel_block_refresh(bool block);

/**
 * @brief Undo esp_metalio_panel_prepare_sleep(): P07 back to input (port 0 read to release INT). The panel
 *        image is kept; the next refresh is a full one.
 */
esp_err_t esp_metalio_panel_resume(void);

/**
 * @brief Set the panel VCOM (for example the calibrated value of the BT audio chip, slot 470).
 *
 * @param vcom_mv 1000..3000 mV, multiple of 10 mV. Kept for the panel init when no driver is registered yet;
 *                otherwise used from the next power-up, and the next refresh is a full one (only when the
 *                value differs from the one in use).
 * @return ESP_OK or ESP_ERR_INVALID_ARG.
 */
esp_err_t esp_metalio_panel_set_vcom_mv(int vcom_mv);

/**
 * @brief VCOM set with esp_metalio_panel_set_vcom_mv(), or `default_mv` when never set.
 */
int esp_metalio_panel_get_vcom_mv(int default_mv);

/**
 * @brief Add a guard pair run around every waveform (for example to block flash writers, which starve the LCD
 *        DMA). `begin` runs before power-up and `end` after power-off, on the committing task. Either may be
 *        NULL.
 *
 * Rules for the callbacks (they run with the panel and guard locks held):
 * - do not call any esp_metalio_panel_* or esp_metalio_power_rail_* function, the panel interface, or
 *   add/remove_int_callback;
 * - keep them short and do not block on the I2C bus;
 * - lock order is "guard lock, then I2C bus lock": a flash writer that the guard blocks takes its own guard
 *   lock first, then esp_metalio_i2c_bus_lock_for_flash(), never the other way round.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (same triple already added), ESP_ERR_NO_MEM.
 */
esp_err_t esp_metalio_panel_add_refresh_guard(esp_metalio_panel_guard_cb_t begin, esp_metalio_panel_guard_cb_t end,
                                              void *user_ctx);

/** @brief Remove a guard pair; waits for a running waveform to finish its `end` calls. */
esp_err_t esp_metalio_panel_remove_refresh_guard(esp_metalio_panel_guard_cb_t begin,
                                                 esp_metalio_panel_guard_cb_t end, void *user_ctx);

/**
 * @brief For the panel driver: run every guard `begin` (`enter` true, in order) or `end` (`enter` false, in
 *        reverse order). A begin/end pair must come from the same task; guards changes wait in between.
 */
void esp_metalio_panel_run_refresh_guards(bool enter);

#ifdef __cplusplus
}
#endif
