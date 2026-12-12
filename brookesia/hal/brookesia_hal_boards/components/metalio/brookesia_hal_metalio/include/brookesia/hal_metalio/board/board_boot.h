/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Parameters of the boot cleanup device (`board_boot` in board_devices.yaml).
 *
 * GPIO masks are split in two words: `_low` covers GPIO0..31, `_high` GPIO32..63.
 */
typedef struct {
    uint32_t hold_release_gpio_mask_low;  /*!< Deep-sleep holds released at boot (SD, I2C, frontlight...) */
    uint32_t hold_release_gpio_mask_high;
    uint32_t irq_clear_gpio_mask_low;     /*!< GPIOs whose retained interrupt state is cleared at boot */
    uint32_t irq_clear_gpio_mask_high;
} esp_metalio_board_boot_config_t;

/**
 * @brief Release deep-sleep GPIO holds, clear retained GPIO interrupts and reset UHCI, once per boot.
 *
 * Deep sleep keeps gpio_hold on the listed pads, and a software reset (including one from another firmware)
 * keeps the previous run's GPIO interrupt enables and UHCI DMA state. The board registers a pre-app_main
 * handler (board_devices.cpp) that initializes this device before app_main and before any other device, so
 * the cleanup never undoes a feature's configuration. Every board device must still declare
 * `depends_on: [board_boot]` (or `[io_expander]`, which depends on it). Replaces the stock firmware's EPD
 * board boot cleanup and MetalioSd_ReleaseHold().
 *
 * @param[in] config Device parameters.
 * @param[out] device_handle Receives the handle.
 * @return ESP_OK or ESP_ERR_INVALID_ARG.
 */
esp_err_t esp_metalio_board_boot_init(const esp_metalio_board_boot_config_t *config, void **device_handle);

/** @brief No-op: the cleanup is not undone. */
esp_err_t esp_metalio_board_boot_deinit(void *device_handle);

/**
 * @brief Install the shared GPIO ISR service once for every Metalio driver (io_expander, keys, touch).
 *
 * gpio_install_isr_service() logs an error when called twice; this wrapper calls it only the first time.
 * Call it from device init (one task at a time, as the board manager does). The flag is never cleared: do not
 * uninstall the service while Metalio drivers are in use.
 */
esp_err_t esp_metalio_board_gpio_isr_service_ensure(void);

#ifdef __cplusplus
}
#endif
