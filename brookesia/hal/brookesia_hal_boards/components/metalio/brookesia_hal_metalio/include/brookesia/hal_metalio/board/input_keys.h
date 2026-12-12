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
 * @brief Keys of the Metalio E-Ink 4 Plus (Board Manager device `keys`).
 *
 * VOL+ (TCA P10), VOL- (TCA P11), POWER (TCA P17), all active low, USER / AI (GPIO61, idle level learned at
 * init from 5 samples; relearned only when the first "press" after init lasts 60 s, i.e. the key was held at init) and the three cover virtual keys fed by the `touch` device. No standard brookesia_hal_interface
 * interface exists for keys, so this is a board API.
 *
 * A `changed` bit whose level did not change means the pin toggled twice (io_expander contract): a released key
 * then gives DOWN, UP, SHORT (never LONG/HOLD).
 *
 * TCA levels come only from the io_expander INT subscriber (this module never reads the TCA input ports: a read
 * clears the chip interrupt and other subscribers would miss the change). One task debounces every key and
 * calls the subscribers. Singleton; the device declares `depends_on: [io_expander]`.
 */

/** @brief Key identifiers. */
typedef enum {
    ESP_METALIO_KEY_POWER = 0, /*!< TCA P17 */
    ESP_METALIO_KEY_VOL_UP,    /*!< TCA P10 */
    ESP_METALIO_KEY_VOL_DOWN,  /*!< TCA P11 */
    ESP_METALIO_KEY_USER,      /*!< GPIO61 (AI assistant key, schematic name BOOT) */
    ESP_METALIO_KEY_VK_HOME,   /*!< Cover virtual key, left ("Menu") */
    ESP_METALIO_KEY_VK_PREV,   /*!< Cover virtual key, right side left ("Back / previous") */
    ESP_METALIO_KEY_VK_NEXT,   /*!< Cover virtual key, right side right ("Next") */
    ESP_METALIO_KEY_NUM,
} esp_metalio_key_t;

/** @brief Key event types. */
typedef enum {
    ESP_METALIO_KEY_EVENT_DOWN = 0, /*!< Debounced press */
    ESP_METALIO_KEY_EVENT_UP,       /*!< Debounced release; `hold_ms` is the press duration */
    ESP_METALIO_KEY_EVENT_SHORT,    /*!< Released before `long_ms` (sent right after UP) */
    ESP_METALIO_KEY_EVENT_LONG,     /*!< Still held at `long_ms` (once per press) */
    ESP_METALIO_KEY_EVENT_HOLD,     /*!< Still held at `hold_ms` (once per press; POWER off, quick settings) */
    ESP_METALIO_KEY_EVENT_NUM,
} esp_metalio_key_event_type_t;

/** @brief One key event. */
typedef struct {
    esp_metalio_key_t key;             /*!< Key */
    esp_metalio_key_event_type_t type; /*!< Event type */
    uint32_t hold_ms;                  /*!< Time since the debounced press, in milliseconds */
} esp_metalio_key_event_t;

/**
 * @brief Key event callback. Runs in the keys task: keep it short; it may call the io_expander API but should not
 *        wait long (the next events are delayed meanwhile).
 */
typedef void (*esp_metalio_key_cb_t)(const esp_metalio_key_event_t *event, void *user_ctx);

/** @brief Parameters of the `keys` device, converted from the generated Board Manager config. */
typedef struct {
    void *io_expander;            /*!< Handle of the `io_expander` device (initialized before) */
    uint8_t vol_up_pin;           /*!< TCA pin of VOL+ (ESP_METALIO_IO_EXPANDER_P10) */
    uint8_t vol_down_pin;         /*!< TCA pin of VOL- (ESP_METALIO_IO_EXPANDER_P11) */
    uint8_t power_pin;            /*!< TCA pin of POWER (ESP_METALIO_IO_EXPANDER_P17) */
    gpio_num_t user_gpio_num;     /*!< USER key GPIO (61); GPIO_NUM_NC for none */
    uint16_t debounce_ms;         /*!< Debounce of the physical keys; 0 selects 30 */
    uint16_t long_ms;             /*!< LONG threshold; 0 selects 500 */
    uint16_t hold_ms;             /*!< HOLD threshold; 0 selects 3000 */
} esp_metalio_keys_config_t;

/**
 * @brief Configure the TCA key pins as inputs, the USER GPIO and its ISR, start the keys task and subscribe to
 *        the io_expander INT line.
 *
 * Keys already pressed at init are ignored until released (no event).
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized), ESP_ERR_NO_MEM, or a driver
 *         error.
 */
esp_err_t esp_metalio_keys_init(const esp_metalio_keys_config_t *config, void **device_handle);

/** @brief Unsubscribe, stop the task and remove the USER ISR. Call from a task, not from a key callback. */
esp_err_t esp_metalio_keys_deinit(void *device_handle);

/**
 * @brief Subscribe to key events (up to 4). The same pair cannot be added twice.
 *
 * Can be called before the `keys` device is initialized; events start when it is.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already added), ESP_ERR_NO_MEM (table full).
 */
esp_err_t esp_metalio_keys_add_callback(esp_metalio_key_cb_t cb, void *user_ctx);

/**
 * @brief Unsubscribe. After it returns the callback is not called again (unless called from the callback itself).
 */
esp_err_t esp_metalio_keys_remove_callback(esp_metalio_key_cb_t cb, void *user_ctx);

/** @brief Debounced state; false for an ignored press (held since init or resume). */
bool esp_metalio_keys_is_down(esp_metalio_key_t key);

/**
 * @brief Feed a cover virtual key edge (used by the `touch` device). Non-blocking; no-op before init.
 *
 * Virtual keys are not debounced (the touch controller already filters).
 */
void esp_metalio_keys_inject_virtual(esp_metalio_key_t key, bool down);

/**
 * @brief Mask the key pins before sleep: P10/P11 latch = 1 then output (as the stock firmware, so switching them
 *        back to input does not look like a press); P17 stays an input (wake key); the USER ISR is disabled.
 *        A physical key reported down gets its UP (no SHORT) before the state is dropped.
 *
 * Call from a task, not while holding the I2C bus lock. Events stop until esp_metalio_keys_resume().
 */
esp_err_t esp_metalio_keys_prepare_sleep(void);

/** @brief Undo esp_metalio_keys_prepare_sleep(): P10/P11 back to inputs, USER ISR on, keys held now are ignored. */
esp_err_t esp_metalio_keys_resume(void);

/** @brief Learned idle level of the USER GPIO (true = high), or false when not initialized. */
bool esp_metalio_keys_get_user_idle_level(void);

/** @brief Name of a key ("POWER", "VOL+", ...). */
const char *esp_metalio_keys_name(esp_metalio_key_t key);

/** @brief Name of an event type ("DOWN", "UP", ...). */
const char *esp_metalio_keys_event_name(esp_metalio_key_event_type_t type);

#ifdef __cplusplus
}
#endif
