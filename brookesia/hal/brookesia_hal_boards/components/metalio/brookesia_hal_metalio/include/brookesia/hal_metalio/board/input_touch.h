/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief FT6336U touch controller of the Metalio E-Ink 4 Plus (Board Manager device `touch`).
 *
 * Applications use the standard `display::TouchIface` (device plugin `MetalioTouch`, registered by the board);
 * this C API is the driver behind it plus board extras (raw coordinates, chip info, pause).
 *
 * One task samples the chip: the INT GPIO falling edge wakes it, it reads every 10 ms while the INT line is low
 * (G_MODE 0: low while touched) and only checks the INT level when idle (one fallback read per second). Reads go
 * through `esp_metalio_i2c_bus_read_reg()` (bus lock held). Raw points are mapped to the portrait UI with the stock
 * firmware rule (`map_to_logical`), shifted by the offsets, then rotated. Touches on the cover strip (raw Y around
 * `vk_y`) never reach the UI: they drive the virtual keys of the `keys` device
 * (`esp_metalio_keys_inject_virtual()`). The device declares `depends_on: [io_expander, keys]`.
 *
 * Reset is TCA P12, shared with the 4G modem and the camera (`esp_metalio_board_pulse_shared_reset()`).
 */

/** @brief Maximum number of points reported by the FT6336U. */
#define ESP_METALIO_TOUCH_MAX_POINTS (2)

/** @brief UI rotation, clockwise from the native portrait (684 x 1216). */
typedef enum {
    ESP_METALIO_TOUCH_ROTATION_0 = 0,   /*!< Portrait 684 x 1216 */
    ESP_METALIO_TOUCH_ROTATION_90,      /*!< Landscape 1216 x 684 */
    ESP_METALIO_TOUCH_ROTATION_180,     /*!< Portrait, inverted */
    ESP_METALIO_TOUCH_ROTATION_270,     /*!< Landscape, inverted */
    ESP_METALIO_TOUCH_ROTATION_NUM,
} esp_metalio_touch_rotation_t;

/** @brief Parameters of the `touch` device, converted from the generated Board Manager config. */
typedef struct {
    uint8_t i2c_addr;              /*!< Seven-bit address (0x38) */
    gpio_num_t int_gpio_num;       /*!< INT GPIO (5), owned by this device; GPIO_NUM_NC polls every 20 ms */
    bool reset_on_init;            /*!< Pulse the shared reset P12 before probing (stock firmware does) */
    uint16_t width;                /*!< Portrait width (684) */
    uint16_t height;               /*!< Portrait height (1216) */
    esp_metalio_touch_rotation_t rotation; /*!< Initial rotation */
    int16_t offset_x;              /*!< Portrait fine-tune (stock DISPLAY_TOUCH_OFFSET_X) */
    int16_t offset_y;              /*!< Portrait fine-tune (stock DISPLAY_TOUCH_OFFSET_Y) */
    uint16_t vk_y;                 /*!< Raw Y of the cover virtual keys (1600); 0 disables them */
    uint16_t vk_tolerance;         /*!< Hit tolerance in raw units (30) */
    uint16_t vk_home_x;            /*!< Raw X of HOME (100) */
    uint16_t vk_prev_x;            /*!< Raw X of PREV (200) */
    uint16_t vk_next_x;            /*!< Raw X of NEXT (300) */
} esp_metalio_touch_config_t;

/** @brief One on-screen point, in rotated UI coordinates. */
typedef struct {
    int16_t x;        /*!< X */
    int16_t y;        /*!< Y */
    uint8_t weight;   /*!< Touch weight (pressure) */
    uint8_t track_id; /*!< Controller track id */
} esp_metalio_touch_point_t;

/** @brief Chip identification, read from the controller. */
typedef struct {
    uint8_t chip_id;   /*!< Reg 0xA3 (0x64 for FT6336U) */
    uint8_t fw_ver;    /*!< Reg 0xA6, firmware version */
    uint8_t vendor_id; /*!< Reg 0xA8, panel vendor id */
    uint16_t lib_ver;  /*!< Regs 0xA1..0xA2, library version */
    uint8_t g_mode;    /*!< Reg 0xA4, interrupt mode (0 = INT low while touched) */
} esp_metalio_touch_chip_info_t;

/** @brief Diagnostics. */
typedef struct {
    uint32_t samples;      /*!< Successful reads */
    uint32_t read_errors;  /*!< Failed reads */
    uint32_t irqs;         /*!< INT falling edges */
    int int_level;         /*!< INT GPIO level now, -1 without INT */
    uint8_t raw_count;     /*!< Points in the last frame, cover strip included */
    uint16_t raw_x;        /*!< Raw X of the first point of the last non-empty frame */
    uint16_t raw_y;        /*!< Raw Y of the first point of the last non-empty frame */
    uint8_t max_td_status; /*!< Highest TD_STATUS point count the chip reported since init (2 = two fingers seen) */
} esp_metalio_touch_stats_t;

/**
 * @brief Called by the touch task after each sample that changes the on-screen points (release included).
 *
 * Keep it short and ISR-safe style (give a semaphore, notify a task); the return value is ignored.
 */
typedef bool (*esp_metalio_touch_update_cb_t)(void *user_ctx);

/**
 * @brief Reset (when configured) and probe the chip, set G_MODE 0, configure the INT GPIO and start the task.
 *
 * Blocks about 310 ms when `reset_on_init` is set. Call from a task, not while holding the I2C bus lock.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized), ESP_ERR_NOT_FOUND (no ACK
 *         even after a reset), ESP_ERR_NO_MEM, or a driver error.
 */
esp_err_t esp_metalio_touch_init(const esp_metalio_touch_config_t *config, void **device_handle);

/** @brief Stop the task, remove the INT ISR; releases a pressed virtual key. The chip is left running. */
esp_err_t esp_metalio_touch_deinit(void *device_handle);

/**
 * @brief Copy the latest on-screen points (no bus transfer).
 *
 * A press released before any call saw it (short tap) is latched: the next call returns its last points once,
 * the following one returns 0 points (stock replay). A press on the cover keys or dropped by pause is not latched.
 *
 * @param[out] points Up to `max` points.
 * @param[in] max Capacity of `points`.
 * @param[out] count Number of points copied.
 */
esp_err_t esp_metalio_touch_get_points(esp_metalio_touch_point_t *points, uint8_t max, uint8_t *count);

/**
 * @brief Set the callback called after each update (one slot; NULL clears it). Waits for a running call, so
 *        after it returns the previous callback is not called again. Do not call it from the callback.
 */
esp_err_t esp_metalio_touch_set_update_callback(esp_metalio_touch_update_cb_t cb, void *user_ctx);

/** @brief Change the rotation; the next sample uses it. */
esp_err_t esp_metalio_touch_set_rotation(esp_metalio_touch_rotation_t rotation);

/** @brief Current rotation and the rotated size (width x height of the UI). Any pointer may be NULL. */
esp_err_t esp_metalio_touch_get_geometry(esp_metalio_touch_rotation_t *rotation, uint16_t *width, uint16_t *height);

/** @brief Read the chip identification registers (bus transfer). */
esp_err_t esp_metalio_touch_read_chip_info(esp_metalio_touch_chip_info_t *info);

/** @brief Diagnostics snapshot. */
esp_err_t esp_metalio_touch_get_stats(esp_metalio_touch_stats_t *stats);

/**
 * @brief Pause (true) or resume (false) sampling, nested. Use it around sleep.
 *
 * pause(true) is a barrier: it takes and releases the I2C bus lock, so a read already running has finished when it
 * returns and no new read starts (the task rechecks the pause under the lock). Do not call it from the touch update
 * callback. While paused the touch state is dropped: points cleared (no latched tap), a pressed virtual key
 * released; after resume a finger still down starts a new press. esp_metalio_touch_init() resets the count to 0
 * (as the stock driver), so a pause taken before init is ignored.
 *
 * @return ESP_OK, or ESP_ERR_INVALID_STATE for a resume without pause.
 */
esp_err_t esp_metalio_touch_pause(bool pause);

#ifdef __cplusplus
}
#endif
