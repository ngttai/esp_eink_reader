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

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Battery charger on I2C1 (Board Manager device `charger`, `depends_on: [io_expander]`).
 *
 * The stock firmware names it CX25601N (driver `cx25601n.cc`, 0x6B); the part is not confirmed. Writes, both as the
 * stock firmware: the BATFET shutdown (REG0x18 = 0x01), done only by the low-battery protection
 * (power_battery_guard.h), and the charge current (esp_metalio_charger_set_current_ma, the stock 500 / 1000 /
 * 1500 mA choice). The init starts the protection when `guard.enabled`. It never runs the rest of the stock init
 * (VREG 4.40 V, ITERM...): the cell was only tested to 4.30 V, so nothing here may touch the charge voltage.
 *
 * The device also owns TCA9555 P13 (power-off pulse): its init drives P13 low as an output.
 */

/** @brief Default seven-bit address (stock CX25601N_I2C_ADDR). */
#define ESP_METALIO_CHARGER_I2C_ADDR (0x6B)

/** @brief CHG_STAT field of REG0x1E (stock CX25601N_CHG_STAT_*). */
typedef enum {
    ESP_METALIO_CHARGER_STAT_NOT = 0,    /*!< Not charging, or terminated */
    ESP_METALIO_CHARGER_STAT_CC = 1,     /*!< Trickle, pre-charge or constant current */
    ESP_METALIO_CHARGER_STAT_CV = 2,     /*!< Constant voltage */
    ESP_METALIO_CHARGER_STAT_TOPOFF = 3, /*!< Top-off */
} esp_metalio_charger_stat_t;

/** @brief Device parameters, converted from the generated Board Manager config. */
typedef struct {
    uint8_t i2c_addr;      /*!< Seven-bit address, 0 selects ESP_METALIO_CHARGER_I2C_ADDR */
    uint32_t frequency_hz; /*!< I2C clock, 0 selects the bus default (100 kHz) */
    esp_metalio_battery_guard_config_t guard; /*!< Low-battery protection (needs the `fuel_gauge` device) */
} esp_metalio_charger_config_t;

/** @brief Read-only charger status. */
typedef struct {
    uint8_t part_info;      /*!< REG0x38 */
    uint8_t status1;        /*!< REG0x1E raw */
    uint8_t chg_stat;       /*!< REG0x1E bits 4:3, esp_metalio_charger_stat_t */
    uint8_t vbus_stat;      /*!< REG0x1E bits 2:0: 0 none, 1 SDP, 2 CDP, 3 DCP, 4/5 adapter, 7 OTG */
    bool charge_enabled;    /*!< REG0x16 bit 5 (EN_CHG) */
    bool hiz;               /*!< REG0x16 bit 4 (EN_HIZ) */
    uint32_t vreg_mv;       /*!< Charge voltage setting, REG0x04 bits 7:3 + REG0x05 bits 3:0, 10 mV step */
    uint32_t ichg_ma;       /*!< Charge current setting, REG0x02 bits 7:6 + REG0x03 bits 3:0, 80 mA step */
    uint32_t iterm_ma;      /*!< Termination current, REG0x12 bits 7:3 + REG0x13 bit 0, 10 mA step (from the
                                 stock 0x06 = 60 mA; not confirmed) */
} esp_metalio_charger_status_t;

/**
 * @brief Probe the charger (REG0x38) and drive P13 low as an output. Singleton. No charger register is written.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized, no io_expander), or a bus
 *         error.
 */
esp_err_t esp_metalio_charger_init(const esp_metalio_charger_config_t *config, void **device_handle);

/** @brief Release the handle; P13 stays low. */
esp_err_t esp_metalio_charger_deinit(void *device_handle);

/** @brief Read the status registers. */
esp_err_t esp_metalio_charger_get_status(void *device_handle, esp_metalio_charger_status_t *status);

/**
 * @brief Set the charge current as the stock cx25601n_set_ichg_ma: ICHG (REG0x02 bits 7:6, REG0x03 bits 3:0,
 *        80 mA step, rounded down) and the input current limit IINDPM (REG0x06 bits 7:4, REG0x07 bits 3:0, 20 mA
 *        step) to the same value. Only 500, 1000 and 1500 mA are accepted (applied 480, 960, 1440 mA).
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG (handle or value), or a bus error (the registers may then be half written).
 */
esp_err_t esp_metalio_charger_set_current_ma(void *device_handle, uint32_t ma);

/** @brief Read one register (diagnostics). */
esp_err_t esp_metalio_charger_read_reg(void *device_handle, uint8_t reg, uint8_t *value);

/** @brief Human readable CHG_STAT / VBUS_STAT. */
const char *esp_metalio_charger_stat_str(uint8_t chg_stat);
const char *esp_metalio_charger_vbus_str(uint8_t vbus_stat);

#ifdef __cplusplus
}
#endif
