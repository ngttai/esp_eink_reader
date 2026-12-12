/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Shared I2C1 bus of the Metalio E-Ink 4 Plus (Board Manager peripheral `i2c_master`).
 *
 * TPS65185, TCA9555, FT6336U, BQ27220, PCF8563 and SC7A20H share this bus. The bus is attached by the
 * `io_expander` device; a Board Manager device that uses it must declare `depends_on: [io_expander]`.
 *
 * Locking: one recursive mutex serializes the whole bus. Every `esp_metalio_i2c_bus_*` transfer function
 * and every `esp_metalio_io_expander_*` function takes it internally. To keep a multi-transfer sequence
 * atomic, hold `esp_metalio_i2c_bus_lock()` around it (nesting on the same task is allowed). Keep the lock
 * shorter than 20 ms: the EPD power sequence waits at most 100 ms for it and restarts the chip after
 * repeated failures. Do not call the panel or other blocking HAL interfaces while holding it.
 *
 * Board Manager devices of standard types on this bus (for example `lcd_touch_i2c`) do not take this lock:
 * each of their transfers is serialized only by the IDF driver. Use this lock for multi-transfer sequences of
 * custom devices.
 */

/** @brief Default I2C clock of devices added through this API, in hertz. */
#define ESP_METALIO_I2C_BUS_DEFAULT_SCL_HZ (100000)

/**
 * @brief Get the shared bus handle.
 *
 * The handle stays valid while the `io_expander` device is initialized. Transfers on it must hold the bus
 * lock; prefer the helpers below.
 *
 * @param[out] bus Receives the bus handle.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, or ESP_ERR_INVALID_STATE when the bus is not attached.
 */
esp_err_t esp_metalio_i2c_bus_get_handle(i2c_master_bus_handle_t *bus);

/**
 * @brief Take the bus lock.
 *
 * @param[in] timeout_ms 0 to try once, a negative value to wait forever. Time spent inside a flash window
 *                       (see esp_metalio_i2c_bus_lock_for_flash()) is not charged to the timeout.
 * @return true when the lock is held; release it with esp_metalio_i2c_bus_unlock().
 */
bool esp_metalio_i2c_bus_lock(int32_t timeout_ms);

/** @brief Release the bus lock taken by the current task. */
void esp_metalio_i2c_bus_unlock(void);

/**
 * @brief Take the bus lock for a flash write window.
 *
 * Time inside the window is not charged to other waiters' timeouts. Fails when the current task already holds
 * the lock. Release with esp_metalio_i2c_bus_unlock().
 */
bool esp_metalio_i2c_bus_lock_for_flash(int32_t timeout_ms);

/**
 * @brief Get (or add once) a cached device handle on the shared bus.
 *
 * @param[in] addr Seven-bit address.
 * @param[in] scl_speed_hz Clock for the device; 0 selects ESP_METALIO_I2C_BUS_DEFAULT_SCL_HZ. A later call
 *                         for the same address must use the same clock.
 * @param[out] device Receives the device handle, owned by this module until the bus is detached.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM, or a driver error.
 */
esp_err_t esp_metalio_i2c_bus_get_device(uint8_t addr, uint32_t scl_speed_hz, i2c_master_dev_handle_t *device);

/** @brief Probe a seven-bit address (address phase only, no register access). */
esp_err_t esp_metalio_i2c_bus_probe(uint8_t addr, int timeout_ms);

/** @brief Write `reg` followed by `len` data bytes in one transaction. */
esp_err_t esp_metalio_i2c_bus_write_reg(uint8_t addr, uint8_t reg, const uint8_t *data, size_t len,
                                        int timeout_ms);

/**
 * @brief Read `len` bytes starting at `reg`.
 *
 * @param[in] stop true writes the register pointer and ends with STOP before reading (as the stock firmware
 *                 does for TPS65185/TCA9555); false uses a repeated start.
 */
esp_err_t esp_metalio_i2c_bus_read_reg(uint8_t addr, uint8_t reg, uint8_t *data, size_t len, bool stop,
                                       int timeout_ms);

#ifdef __cplusplus
}
#endif
