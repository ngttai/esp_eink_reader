/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "brookesia/hal_metalio/board/i2c_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Attach the Board Manager I2C peripheral (takes one reference). Called by the `io_expander` device.
 *
 * @param[in] peripheral_name Board Manager peripheral name; must outlive the attachment.
 * @param[in] default_scl_hz Default device clock; 0 selects ESP_METALIO_I2C_BUS_DEFAULT_SCL_HZ.
 */
esp_err_t esp_metalio_i2c_bus_attach(const char *peripheral_name, uint32_t default_scl_hz);

/** @brief Remove the cached devices and release the peripheral reference. */
esp_err_t esp_metalio_i2c_bus_detach(void);

#ifdef __cplusplus
}
#endif
