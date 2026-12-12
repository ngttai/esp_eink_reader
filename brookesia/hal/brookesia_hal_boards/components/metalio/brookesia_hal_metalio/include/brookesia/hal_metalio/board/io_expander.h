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
 * @brief TCA9555 16-pin I2C IO expander of the Metalio E-Ink 4 Plus (Board Manager device `io_expander`).
 *
 * Pin numbers are `port * 8 + bit` (P00 = 0 ... P17 = 15); masks use bit `pin`. Direction bits follow the
 * chip: 1 = input, 0 = output. Get the handle with `esp_board_manager_get_device_handle("io_expander", ...)`
 * (or the `brookesia_hal_board_manager_*` wrapper) after the device is initialized.
 *
 * All functions take the shared I2C bus lock (see `i2c_bus.h`) and keep a shadow of the output and
 * direction registers; writes are read-modify-write on that shadow, so callers that own different pins of
 * the same port do not overwrite each other. Each pin has one owner (see BOARD_MGR.md); do not drive a pin
 * through this API and through a legacy epdiy helper at the same time.
 */

/** @brief Pin numbers. */
enum {
    ESP_METALIO_IO_EXPANDER_P00 = 0,  /*!< TPS65185 VCOM_CTRL (EPD owned) */
    ESP_METALIO_IO_EXPANDER_P01 = 1,  /*!< TPS65185 PWRUP (EPD owned) */
    ESP_METALIO_IO_EXPANDER_P02 = 2,  /*!< TPS65185 WAKEUP (EPD owned) */
    ESP_METALIO_IO_EXPANDER_P03 = 3,  /*!< Vibration motor, active high */
    ESP_METALIO_IO_EXPANDER_P04 = 4,  /*!< Speaker amplifier enable, active high */
    ESP_METALIO_IO_EXPANDER_P05 = 5,  /*!< Camera / screen power, active high */
    ESP_METALIO_IO_EXPANDER_P06 = 6,
    ESP_METALIO_IO_EXPANDER_P07 = 7,  /*!< TPS65185 PWR_GOOD input */
    ESP_METALIO_IO_EXPANDER_P10 = 8,  /*!< VOL+ key input */
    ESP_METALIO_IO_EXPANDER_P11 = 9,  /*!< VOL- key input */
    ESP_METALIO_IO_EXPANDER_P12 = 10, /*!< Shared touch / 4G / camera reset, keep high */
    ESP_METALIO_IO_EXPANDER_P13 = 11, /*!< Power-off pulse output, default low */
    ESP_METALIO_IO_EXPANDER_P14 = 12, /*!< Shared 4G / BT / amplifier power, active high */
    ESP_METALIO_IO_EXPANDER_P15 = 13,
    ESP_METALIO_IO_EXPANDER_P16 = 14, /*!< PCF8563 RTC interrupt input, active low */
    ESP_METALIO_IO_EXPANDER_P17 = 15, /*!< POWER key input */
    ESP_METALIO_IO_EXPANDER_PIN_NUM = 16,
};

/** @brief Mask of one pin. */
#define ESP_METALIO_IO_EXPANDER_BIT(pin) ((uint16_t)(1U << (pin)))

/** @brief Parameters of the `io_expander` device, converted from the generated Board Manager config. */
typedef struct {
    const char *peripheral_name; /*!< Board Manager I2C peripheral name; must outlive the device. */
    uint8_t i2c_addr;            /*!< Seven-bit address. */
    uint32_t frequency_hz;       /*!< I2C clock; also the default clock of esp_metalio_i2c_bus_get_device(). */
    gpio_num_t int_gpio_num;     /*!< Open-drain INT line (shared with SC7A20H INT1), owned by this device:
                                      input, pull-up, falling edge; GPIO_NUM_NC for none. */
    uint16_t output_mask;        /*!< Pins switched to output at init. */
    uint16_t output_levels;      /*!< Levels of `output_mask` pins at init. */
    uint16_t input_mask;         /*!< Pins switched to input at init; other pins keep their current state. */
    uint8_t accel_i2c_addr;      /*!< SC7A20H address whose INT1 is released at init (0 to skip) */
    uint8_t accel_i2c_addr_alt;  /*!< Alternative SC7A20H address (0 to skip) */
} esp_metalio_io_expander_config_t;

/** @brief Snapshot of the driver state. */
typedef struct {
    uint8_t i2c_addr;         /*!< Seven-bit address. */
    gpio_num_t int_gpio_num;  /*!< INT GPIO. */
    uint16_t output;          /*!< Output latch shadow. */
    uint16_t direction;       /*!< Direction shadow (1 = input). */
    bool output_valid;        /*!< false after a failed write: the next write rewrites the whole port. */
} esp_metalio_io_expander_state_t;

/**
 * @brief Attach the shared bus, probe the chip, and apply the default directions and levels.
 *
 * Existing register values are read first; the output latch is written before any direction change, so a
 * pin never drives a stale level. The defaults are applied only on the first init after boot. Configures the
 * INT GPIO, its ISR and the INT task (see add_int_callback). Every device
 * that uses I2C1 or the INT line must declare `depends_on: [io_expander]`. Singleton.
 *
 * @param[in] config Device parameters.
 * @param[out] device_handle Receives the handle.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized with another config),
 *         ESP_ERR_NOT_FOUND (no ACK), or a bus error.
 */
esp_err_t esp_metalio_io_expander_init(const esp_metalio_io_expander_config_t *config, void **device_handle);

/**
 * @brief Stop the INT task, drop all subscribers, detach the bus; pin states are left as they are.
 *
 * A later init re-reads the registers and does not re-apply the defaults (applied once per boot).
 */
esp_err_t esp_metalio_io_expander_deinit(void *device_handle);

/*
 * Reads and INT: any input read (read_inputs, read_port, get_level, by any task) releases the TCA9555 INT. The
 * driver keeps a shared cache of every read and the pins that toggled since the last report, and wakes the INT
 * task, which reports them (changed = (levels ^ last reported levels) | pins toggled in between). A change that
 * some read observed is not lost; a press shorter than the interval between two reads of the chip can still be
 * missed, as with any polled expander. Subscribers still run only in the INT task.
 */

/** @brief Read both input ports (clears the chip interrupt; reported to INT subscribers if changed). */
esp_err_t esp_metalio_io_expander_read_inputs(void *device_handle, uint16_t *levels);

/** @brief Read one input port (0 or 1); clears the interrupt of that port only. */
esp_err_t esp_metalio_io_expander_read_port(void *device_handle, uint8_t port, uint8_t *levels);

/**
 * @brief Latest input levels known to the driver (from the last read by anyone), without I2C access.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (not initialized, or both ports not read yet).
 */
esp_err_t esp_metalio_io_expander_get_cached_inputs(void *device_handle, uint16_t *levels);

/** @brief Read the input level of one pin. */
esp_err_t esp_metalio_io_expander_get_level(void *device_handle, uint8_t pin, bool *level);

/**
 * @brief Set the output latch of the `mask` pins to `levels`; other pins keep their shadow value.
 *
 * Writes only ports whose latch changes (all touched ports after a failed write).
 */
esp_err_t esp_metalio_io_expander_write_outputs(void *device_handle, uint16_t mask, uint16_t levels);

/** @brief Set the output latch of one pin. */
esp_err_t esp_metalio_io_expander_set_level(void *device_handle, uint8_t pin, bool level);

/**
 * @brief Set the direction of the `mask` pins: bits set in `input_bits` become inputs, the rest outputs.
 *
 * A pin switched to output immediately drives its latch: set the level with write_outputs() first.
 */
esp_err_t esp_metalio_io_expander_set_direction(void *device_handle, uint16_t mask, uint16_t input_bits);

/** @brief Get the shadow state (takes the bus lock, no bus transfer). */
esp_err_t esp_metalio_io_expander_get_state(void *device_handle, esp_metalio_io_expander_state_t *state);

/**
 * @brief INT line callback. Runs in the io_expander INT task (not in an ISR), after both input ports were read
 *        (which releases the TCA9555 INT).
 *
 * @param levels Input levels of all 16 pins.
 * @param changed Pins whose level changed since the previous call to the subscribers (not since the previous
 *                chip read: reads by other tasks are reported too). Only input pins are reported. A bit set
 *                while the pin's level in `levels` equals the previously reported one means the pin changed an
 *                even number of times (>= 2, for example a short press: DOWN then UP). Changes are not counted:
 *                DOWN-UP-DOWN looks like a single change; 0xFFFF on the first call after the
 *                subscriber was added (initial state). Subscribers added with add_int_callback() are called only
 *                when it is non-zero. With ESP_METALIO_IO_EXPANDER_INT_ON_LINE (add_int_callback_ex()) they are
 *                also called with 0 when the line fired without a TCA change (for example SC7A20H INT1).
 * @param user_ctx Context passed at registration.
 *
 * Keep it short and do not block: all subscribers share the task. It may call the io_expander API and
 * add/remove subscribers, but not APIs that wait (esp_metalio_power_rail_*, esp_metalio_board_pulse_shared_reset,
 * the panel): hand such work to the feature's own task.
 */
typedef void (*esp_metalio_io_expander_int_cb_t)(uint16_t levels, uint16_t changed, void *user_ctx);

/**
 * @brief Subscribe to the INT line (TCA9555 input change, SC7A20H INT1). Up to 8 subscribers.
 *
 * The callback is called once soon after with the current levels (`changed` = 0xFFFF).
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (no INT line, or same pair already added),
 *         ESP_ERR_NO_MEM.
 */
esp_err_t esp_metalio_io_expander_add_int_callback(void *device_handle, esp_metalio_io_expander_int_cb_t cb,
                                                   void *user_ctx);

/** @brief Flag for add_int_callback_ex(): also call the subscriber when the INT line is low and no TCA pin
 *         changed (`changed` == 0), at most once per INT cycle (each edge, then each backoff poll period of
 *         50 ms up to 1 s while the line stays low). */
#define ESP_METALIO_IO_EXPANDER_INT_ON_LINE (1U << 0)

/**
 * @brief Subscribe with flags (ESP_METALIO_IO_EXPANDER_INT_*). add_int_callback() is the same with flags = 0.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG (NULL callback or unknown flag), ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM.
 */
esp_err_t esp_metalio_io_expander_add_int_callback_ex(void *device_handle, esp_metalio_io_expander_int_cb_t cb,
                                                      void *user_ctx, uint32_t flags);

/**
 * @brief Unsubscribe. After it returns the callback is not called again (unless called from the callback).
 *
 * Waits for a running dispatch: do not call it while holding a lock that a subscriber callback takes
 * (callbacks may take the I2C bus lock, so not while holding esp_metalio_i2c_bus_lock() either).
 */
esp_err_t esp_metalio_io_expander_remove_int_callback(void *device_handle, esp_metalio_io_expander_int_cb_t cb,
                                                      void *user_ctx);

/**
 * @brief Read the current level of the INT line (GPIO2): 0 = asserted (low), 1 = idle. Read only: no I2C
 *        access, so it does not release the TCA9555 INT. Use it to check the line is idle before sleeping.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (no INT line or device not initialized).
 */
esp_err_t esp_metalio_io_expander_int_line_level(void *device_handle, int *level);

/**
 * @brief Arm (or disarm) the INT line as a light-sleep GPIO wake-up source (low level).
 *
 * Call with true right before esp_light_sleep_start() and with false after wake-up. While armed the edge
 * interrupt is disabled; disarming restores it and re-reads the inputs. Check that the line is high before
 * sleeping (a pending INT wakes immediately).
 */
esp_err_t esp_metalio_io_expander_enable_wakeup(void *device_handle, bool enable);

/**
 * @brief Arm (or disarm) the INT line as a deep-sleep EXT1 wake-up source (ANY_LOW), as the stock firmware.
 *
 * Before deep sleep, leave only the wake pins (for example P17 POWER) as TCA inputs and mask the others as
 * outputs (each pin owner does it; P07 by esp_metalio_panel_prepare_sleep()), and check that the line is high.
 *
 * @return ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_NOT_SUPPORTED (GPIO cannot wake), or a sleep API error.
 */
esp_err_t esp_metalio_io_expander_enable_deep_wakeup(void *device_handle, bool enable);

#ifdef __cplusplus
}
#endif
