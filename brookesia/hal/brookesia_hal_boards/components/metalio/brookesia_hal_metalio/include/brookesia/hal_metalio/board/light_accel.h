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
 * @brief SC7A20H 3-axis accelerometer on I2C1 (Board Manager device `accel`, `depends_on: [io_expander]`).
 *
 * Register compatible with LIS2DH12. Sampling: 100 Hz, X/Y/Z, high resolution, +-2 g, 1 mg/LSB (stock sc7a20h.cc).
 * Its INT1 is wired-AND with the TCA9555 INT on GPIO2, owned by `io_expander`; the core releases INT1 at boot.
 * The motion interrupt (AOI1) is only enabled by esp_metalio_accel_enable_motion_int(): an io_expander INT
 * subscriber wakes a small accel task. With a core that defines ESP_METALIO_IO_EXPANDER_INT_ON_LINE the subscriber
 * is added with that flag (also called for an SC7A20H-only INT); otherwise the task also reads the GPIO2 level every
 * ESP_METALIO_ACCEL_INT_POLL_MS, because the older core skips subscribers when no TCA pin changed. Functions take the module mutex and the I2C bus lock (short); do not call them while
 * holding esp_metalio_i2c_bus_lock(), nor from an io_expander INT callback or the motion callback.
 */

/** @brief Parameters of the `accel` device. */
typedef struct {
    uint8_t i2c_addr;     /*!< First address tried (0x19, SDO high) */
    uint8_t i2c_addr_alt; /*!< Second address (0x18, SDO low), 0 to skip */
} esp_metalio_accel_config_t;

/** @brief Screen orientation from gravity (board axes as the stock reader: X portrait, +Y landscape left). */
typedef enum {
    ESP_METALIO_ACCEL_ORIENT_UNKNOWN = 0,   /*!< No dominant axis (tilted, moving) */
    ESP_METALIO_ACCEL_ORIENT_PORTRAIT,      /*!< X dominant over Y, X > 0 (upright, verified on HW 2026-11-27) */
    ESP_METALIO_ACCEL_ORIENT_PORTRAIT_INV,  /*!< X dominant, X < 0 */
    ESP_METALIO_ACCEL_ORIENT_LANDSCAPE_LEFT,/*!< Y dominant, Y > 0 */
    ESP_METALIO_ACCEL_ORIENT_LANDSCAPE_RIGHT,/*!< Y dominant, Y < 0 */
    ESP_METALIO_ACCEL_ORIENT_FLAT,          /*!< Neither X nor Y dominates, Z does (lying on a table) */
} esp_metalio_accel_orient_t;

/** @brief Gravity threshold and axis dominance of the stock reader (book_reader_orient.cc). */
#define ESP_METALIO_ACCEL_ORIENT_THRESHOLD_MG (550)
#define ESP_METALIO_ACCEL_ORIENT_DOMINANCE_MG (150)

/** @brief Period of the GPIO2 level check while the motion interrupt is enabled (core without INT_ON_LINE). */
#define ESP_METALIO_ACCEL_INT_POLL_MS (100)

/**
 * @brief Motion callback. Runs in the accel task after AOI1_SRC was read (which releases INT1) and reported IA.
 *        Keep it short; do not call esp_metalio_accel_* from it, nor a power API that waits
 *        (esp_metalio_power_add/remove_sleep_hook(), _light_sleep(), _deep_sleep()): the light sleep hook stops this
 *        task while the power mutex is held (deadlock).
 */
typedef void (*esp_metalio_accel_motion_cb_t)(uint8_t aoi1_src, void *user_ctx);

/**
 * @brief Probe `i2c_addr` then `i2c_addr_alt`, read WHO_AM_I, start sampling with INT1 off. Singleton.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (no io_expander / other config), ESP_ERR_NOT_FOUND
 *         (no ACK on either address), or a bus error.
 */
esp_err_t esp_metalio_accel_init(const esp_metalio_accel_config_t *config, void **device_handle);

/** @brief Release INT1 (esp_metalio_accel_release_int_line()) and forget the chip. */
esp_err_t esp_metalio_accel_deinit(void *device_handle);

/** @brief Address in use and last WHO_AM_I (known values 0x11, 0x33, 0x32, 0x44). */
esp_err_t esp_metalio_accel_get_id(uint8_t *addr, uint8_t *who_am_i);

/** @brief Start (100 Hz) or stop (1 Hz, axes off; no power-down, it can clamp INT1) sampling. */
esp_err_t esp_metalio_accel_set_sampling(bool enable);

/** @brief Latest sample in mg. ESP_ERR_INVALID_STATE when sampling is off. */
esp_err_t esp_metalio_accel_read_mg(int16_t *x, int16_t *y, int16_t *z);

/** @brief Orientation of a sample (pure function). */
esp_metalio_accel_orient_t esp_metalio_accel_orient_from_mg(int16_t x, int16_t y, int16_t z);

/** @brief Read a sample and classify it. `x/y/z` may be NULL. */
esp_err_t esp_metalio_accel_get_orientation(esp_metalio_accel_orient_t *orient, int16_t *x, int16_t *y, int16_t *z);

/** @brief Short name of an orientation ("portrait", "land_left"...). */
const char *esp_metalio_accel_orient_name(esp_metalio_accel_orient_t orient);

/**
 * @brief Enable the AOI1 motion interrupt on INT1 (open drain, active low, latched; high-pass filtered; OR of
 *        X/Y/Z high, threshold `threshold_mg`, about 16 mg/LSB; stock 256 mg) and subscribe to the INT line.
 *
 * Starts sampling. `cb` may be NULL (the latch is still cleared on each INT). @return ESP_OK,
 * ESP_ERR_INVALID_STATE (already enabled, or not initialized), or an io_expander / bus error.
 */
esp_err_t esp_metalio_accel_enable_motion_int(uint16_t threshold_mg, esp_metalio_accel_motion_cb_t cb, void *user_ctx);

/** @brief Disable the motion interrupt: release INT1 and unsubscribe. Sampling is left as it is. */
esp_err_t esp_metalio_accel_disable_motion_int(void);

/** @brief What the app had switched on, saved before sleep and restored after wake-up (see light sleep hook). */
typedef struct {
    bool sampling;                    /*!< Sampling on (also true while the motion interrupt is on) */
    bool motion_int;                  /*!< Motion interrupt on */
    uint16_t threshold_mg;            /*!< Threshold passed to esp_metalio_accel_enable_motion_int() */
    esp_metalio_accel_motion_cb_t cb; /*!< Its callback */
    void *user_ctx;                   /*!< Its context */
} esp_metalio_accel_run_state_t;

/** @brief Read the run state. @return ESP_OK, ESP_ERR_INVALID_ARG, or ESP_ERR_INVALID_STATE (not initialized;
 *         `state` is cleared). */
esp_err_t esp_metalio_accel_get_run_state(esp_metalio_accel_run_state_t *state);

/**
 * @brief Release the shared INT line before sleep (stock MetalioAccel_ReleaseIntLine): unsubscribe, AOI1 and INT1
 *        off, clear the latch, sampling off, INT1 push-pull idle (stock WriteSilenceRegs).
 *
 * Works without the device being initialized (probes both board addresses, needs `io_expander`). Sampling must be
 * restarted with esp_metalio_accel_set_sampling(true) after wake-up.
 */
esp_err_t esp_metalio_accel_release_int_line(void);

#ifdef __cplusplus
}
#endif
